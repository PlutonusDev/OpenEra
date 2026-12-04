// The Gaming Runtime shims: XTaskQueue, XAsync and the XGameRuntime / XSystem
// queries, called the way a title calls them.
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <Unknwn.h>
#include <Windows.h>
#include <catch2/catch_test_macros.hpp>

#include "Core/Logger.h"
#include "Kernel/Async.h"
#include "Kernel/GameRuntimeShims.h"
#include "Kernel/Recording.h"
#include "Kernel/ShimModule.h"
#include "Kernel/StubRegistry.h"
#include "Kernel/TaskQueue.h"

using namespace OpenEra::Kernel;
using namespace OpenEra::Kernel::Gdk;

namespace
{
using Mode = TaskQueueDispatchMode;
using Port = TaskQueuePort;

// A queue closed at the end of the test.
class Queue
{
public:
    Queue(Mode work, Mode completion) { REQUIRE(TaskQueueCreate(work, completion, &m_handle) == kOk); }
    explicit Queue(TaskQueueHandle handle) noexcept
        : m_handle(handle)
    {
    }
    ~Queue() { TaskQueueCloseHandle(m_handle); }
    Queue(const Queue&) = delete;
    Queue& operator=(const Queue&) = delete;
    Queue(Queue&&) = delete;
    Queue& operator=(Queue&&) = delete;

    [[nodiscard]] TaskQueueHandle Get() const noexcept { return m_handle; }

private:
    TaskQueueHandle m_handle = nullptr;
};

struct Log
{
    std::mutex Mutex;
    std::vector<std::string> Events;

    void Add(std::string event)
    {
        const std::scoped_lock lock(Mutex);
        Events.push_back(std::move(event));
    }
};

struct Tagged
{
    Log* Target;
    const char* Name;
};

void Record(void* context, bool canceled)
{
    const auto* tagged = static_cast<Tagged*>(context);
    tagged->Target->Add(std::string(tagged->Name) + (canceled ? " canceled" : ""));
}

void Count(void* context, bool /*canceled*/)
{
    ++*static_cast<std::atomic<int>*>(context);
}

// Waits up to a second for `condition`.
template <typename Condition>
bool Eventually(Condition condition)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!condition())
    {
        if (std::chrono::steady_clock::now() > deadline)
        {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
}
} // namespace

TEST_CASE("Manual queues run callbacks in order when dispatched", "[gdk][taskqueue]")
{
    const Queue queue(Mode::Manual, Mode::Manual);
    Log log;
    std::array<Tagged, 3> tags{
        {{.Target = &log, .Name = "a"}, {.Target = &log, .Name = "b"}, {.Target = &log, .Name = "c"}}};
    for (auto& tag : tags)
    {
        REQUIRE(TaskQueueSubmitCallback(queue.Get(), Port::Work, &tag, &Record) == kOk);
    }
    Tagged done{.Target = &log, .Name = "done"};
    REQUIRE(TaskQueueSubmitCallback(queue.Get(), Port::Completion, &done, &Record) == kOk);

    CHECK(log.Events.empty());
    CHECK(TaskQueueDispatch(queue.Get(), Port::Work, 0));
    CHECK(log.Events == std::vector<std::string>{"a"});
    while (TaskQueueDispatch(queue.Get(), Port::Work, 0))
    {
    }
    CHECK(log.Events == std::vector<std::string>{"a", "b", "c"});
    CHECK(TaskQueueDispatch(queue.Get(), Port::Completion, 0));
    CHECK(log.Events.back() == "done");
    CHECK_FALSE(TaskQueueDispatch(queue.Get(), Port::Completion, 10)); // Times out empty.
}

TEST_CASE("Thread pool, serialized and immediate ports dispatch themselves", "[gdk][taskqueue]")
{
    SECTION("thread pool")
    {
        const Queue queue(Mode::ThreadPool, Mode::ThreadPool);
        std::atomic<int> count{0};
        for (int index = 0; index < 50; ++index)
        {
            REQUIRE(TaskQueueSubmitCallback(queue.Get(), Port::Work, &count, &Count) == kOk);
        }
        CHECK(Eventually([&] { return count == 50; }));
    }

    SECTION("serialized thread pool runs one at a time, in order")
    {
        const Queue queue(Mode::SerializedThreadPool, Mode::Manual);
        struct State
        {
            std::atomic<int> Running{0};
            std::atomic<int> MaxRunning{0};
            std::mutex Mutex;
            std::vector<int> Order;
        } state;
        struct Item
        {
            State* Shared;
            int Index;
        };
        std::vector<Item> items;
        items.reserve(20);
        for (int index = 0; index < 20; ++index)
        {
            items.push_back({.Shared = &state, .Index = index});
        }
        const auto run = [](void* context, bool /*canceled*/)
        {
            auto* item = static_cast<Item*>(context);
            const int running = ++item->Shared->Running;
            int seen = item->Shared->MaxRunning;
            while (running > seen && !item->Shared->MaxRunning.compare_exchange_weak(seen, running))
            {
            }
            std::this_thread::sleep_for(std::chrono::microseconds(200));
            {
                const std::scoped_lock lock(item->Shared->Mutex);
                item->Shared->Order.push_back(item->Index);
            }
            --item->Shared->Running;
        };
        for (auto& item : items)
        {
            REQUIRE(TaskQueueSubmitCallback(queue.Get(), Port::Work, &item, run) == kOk);
        }
        CHECK(Eventually(
            [&]
            {
                const std::scoped_lock lock(state.Mutex);
                return state.Order.size() == 20;
            }));
        CHECK(state.MaxRunning == 1);
        for (int index = 0; index < 20; ++index)
        {
            CHECK(state.Order.at(static_cast<size_t>(index)) == index);
        }
    }

    SECTION("immediate runs on the submitting thread before returning")
    {
        const Queue queue(Mode::Immediate, Mode::Immediate);
        struct Seen
        {
            DWORD Thread = 0;
        } seen;
        const auto run = [](void* context, bool /*canceled*/)
        { static_cast<Seen*>(context)->Thread = GetCurrentThreadId(); };
        REQUIRE(TaskQueueSubmitCallback(queue.Get(), Port::Completion, &seen, run) == kOk);
        CHECK(seen.Thread == GetCurrentThreadId());
    }
}

TEST_CASE("Delayed callbacks arrive after their delay", "[gdk][taskqueue]")
{
    const Queue queue(Mode::Manual, Mode::Manual);
    std::atomic<int> count{0};
    const auto start = std::chrono::steady_clock::now();
    REQUIRE(TaskQueueSubmitDelayedCallback(queue.Get(), Port::Work, 50, &count, &Count) == kOk);
    CHECK_FALSE(TaskQueueDispatch(queue.Get(), Port::Work, 0));
    CHECK(TaskQueueDispatch(queue.Get(), Port::Work, 5'000));
    CHECK(count == 1);
    CHECK(std::chrono::steady_clock::now() - start >= std::chrono::milliseconds(40));
}

TEST_CASE("Terminating a queue cancels what's queued, then reports", "[gdk][taskqueue]")
{
    const Queue queue(Mode::Manual, Mode::Manual);
    Log log;
    Tagged work{.Target = &log, .Name = "work"};
    Tagged completion{.Target = &log, .Name = "completion"};
    Tagged delayed{.Target = &log, .Name = "delayed"};
    REQUIRE(TaskQueueSubmitCallback(queue.Get(), Port::Completion, &completion, &Record) == kOk);
    REQUIRE(TaskQueueSubmitCallback(queue.Get(), Port::Work, &work, &Record) == kOk);
    REQUIRE(TaskQueueSubmitDelayedCallback(queue.Get(), Port::Work, 60'000, &delayed, &Record) == kOk);
    const auto terminated = [](void* context) { static_cast<Log*>(context)->Add("terminated"); };

    REQUIRE(TaskQueueTerminate(queue.Get(), true, &log, terminated) == kOk);
    CHECK(log.Events ==
          std::vector<std::string>{"delayed canceled", "work canceled", "completion canceled", "terminated"});
    std::atomic<int> count{0};
    CHECK(TaskQueueSubmitCallback(queue.Get(), Port::Work, &count, &Count) == kAbort);
    CHECK_FALSE(TaskQueueDispatch(queue.Get(), Port::Work, INFINITE)); // Returns at once.

    SECTION("asynchronously, the callback still arrives")
    {
        const Queue other(Mode::ThreadPool, Mode::ThreadPool);
        std::atomic<int> done{0};
        const auto finished = [](void* context) { ++*static_cast<std::atomic<int>*>(context); };
        REQUIRE(TaskQueueTerminate(other.Get(), false, &done, finished) == kOk);
        CHECK(Eventually([&] { return done == 1; }));
    }
}

// #131: a manual queue's callbacks reach the title only through its own dispatch calls, which return false
// once terminated, so termination without waiting is finished before it returns.
TEST_CASE("Terminating a manual queue without waiting cancels and reports before returning", "[gdk][taskqueue]")
{
    const Queue queue(Mode::Manual, Mode::Manual);
    Log log;
    Tagged work{.Target = &log, .Name = "work"};
    Tagged completion{.Target = &log, .Name = "completion"};
    Tagged delayed{.Target = &log, .Name = "delayed"};
    REQUIRE(TaskQueueSubmitCallback(queue.Get(), Port::Completion, &completion, &Record) == kOk);
    REQUIRE(TaskQueueSubmitCallback(queue.Get(), Port::Work, &work, &Record) == kOk);
    REQUIRE(TaskQueueSubmitDelayedCallback(queue.Get(), Port::Work, 50, &delayed, &Record) == kOk);
    const auto terminated = [](void* context) { static_cast<Log*>(context)->Add("terminated"); };

    REQUIRE(TaskQueueTerminate(queue.Get(), false, &log, terminated) == kOk);
    CHECK(log.Events ==
          std::vector<std::string>{"delayed canceled", "work canceled", "completion canceled", "terminated"});
    CHECK_FALSE(TaskQueueDispatch(queue.Get(), Port::Completion, 0));
}

TEST_CASE("Monitors see each submission", "[gdk][taskqueue]")
{
    const Queue queue(Mode::Manual, Mode::Manual);
    struct Seen
    {
        TaskQueueHandle Queue = nullptr;
        std::vector<Port> Ports;
    } seen;
    const auto monitor = [](void* context, TaskQueueHandle handle, Port port)
    {
        auto* state = static_cast<Seen*>(context);
        state->Queue = handle;
        state->Ports.push_back(port);
    };
    TaskQueueRegistrationToken token{};
    REQUIRE(TaskQueueRegisterMonitor(queue.Get(), &seen, monitor, &token) == kOk);
    std::atomic<int> count{0};
    REQUIRE(TaskQueueSubmitCallback(queue.Get(), Port::Work, &count, &Count) == kOk);
    REQUIRE(TaskQueueSubmitCallback(queue.Get(), Port::Completion, &count, &Count) == kOk);
    CHECK(seen.Queue == queue.Get());
    CHECK(seen.Ports == std::vector<Port>{Port::Work, Port::Completion});

    TaskQueueUnregisterMonitor(queue.Get(), token);
    REQUIRE(TaskQueueSubmitCallback(queue.Get(), Port::Work, &count, &Count) == kOk);
    CHECK(seen.Ports.size() == 2);
}

TEST_CASE("Waiters run when their handle is signalled", "[gdk][taskqueue]")
{
    const Queue queue(Mode::Manual, Mode::Manual);
    auto* const event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    REQUIRE(event != nullptr);
    std::atomic<int> count{0};
    TaskQueueRegistrationToken token{};
    REQUIRE(TaskQueueRegisterWaiter(queue.Get(), Port::Work, event, &count, &Count, &token) == kOk);
    CHECK_FALSE(TaskQueueDispatch(queue.Get(), Port::Work, 20));

    SetEvent(event);
    CHECK(TaskQueueDispatch(queue.Get(), Port::Work, 5'000));
    CHECK(count == 1);
    SetEvent(event); // Re-armed after the callback.
    CHECK(TaskQueueDispatch(queue.Get(), Port::Work, 5'000));
    CHECK(count == 2);

    TaskQueueUnregisterWaiter(queue.Get(), token);
    SetEvent(event);
    CHECK_FALSE(TaskQueueDispatch(queue.Get(), Port::Work, 50));
    CloseHandle(event);
}

TEST_CASE("Composite queues and duplicated handles share ports", "[gdk][taskqueue]")
{
    TaskQueueHandle original = nullptr;
    REQUIRE(TaskQueueCreate(Mode::Manual, Mode::Manual, &original) == kOk);
    TaskQueuePortHandle work = nullptr;
    TaskQueuePortHandle completion = nullptr;
    REQUIRE(TaskQueueGetPort(original, Port::Work, &work) == kOk);
    REQUIRE(TaskQueueGetPort(original, Port::Completion, &completion) == kOk);
    TaskQueueHandle composite = nullptr;
    // Swapped on purpose: the composite's work port is the original's completion port.
    // NOLINTNEXTLINE(readability-suspicious-call-argument)
    REQUIRE(TaskQueueCreateComposite(completion, work, &composite) == kOk);
    TaskQueueHandle duplicate = nullptr;
    REQUIRE(TaskQueueDuplicateHandle(original, &duplicate) == kOk);
    TaskQueueCloseHandle(original); // The duplicate and the composite keep it alive.

    std::atomic<int> count{0};
    REQUIRE(TaskQueueSubmitCallback(composite, Port::Work, &count, &Count) == kOk);
    CHECK_FALSE(TaskQueueDispatch(duplicate, Port::Work, 0));
    CHECK(TaskQueueDispatch(duplicate, Port::Completion, 0));
    CHECK(count == 1);

    TaskQueueCloseHandle(composite);
    TaskQueueCloseHandle(duplicate);
}

TEST_CASE("The process task queue can be replaced and cleared", "[gdk][taskqueue]")
{
    TaskQueueHandle initial = nullptr;
    REQUIRE(TaskQueueGetCurrentProcessTaskQueue(&initial));
    CHECK(initial != nullptr);

    const Queue mine(Mode::Manual, Mode::Manual);
    TaskQueueSetCurrentProcessTaskQueue(mine.Get());
    TaskQueueHandle current = nullptr;
    CHECK(TaskQueueGetCurrentProcessTaskQueue(&current));
    CHECK(current == mine.Get());
    TaskQueueCloseHandle(current);

    // Null queues fall back to the process queue.
    std::atomic<int> count{0};
    REQUIRE(TaskQueueSubmitCallback(nullptr, Port::Work, &count, &Count) == kOk);
    CHECK(TaskQueueDispatch(mine.Get(), Port::Work, 0));
    CHECK(count == 1);

    TaskQueueSetCurrentProcessTaskQueue(nullptr);
    CHECK_FALSE(TaskQueueGetCurrentProcessTaskQueue(&current));
    CHECK(current == nullptr);
    CHECK(TaskQueueSubmitCallback(nullptr, Port::Work, &count, &Count) == kInvalidArgument);

    TaskQueueSetCurrentProcessTaskQueue(initial);
    TaskQueueCloseHandle(initial);
}

namespace
{
// An XAsync provider that records its ops and returns a 4-byte payload.
struct Provider
{
    std::vector<AsyncOp> Ops;
    bool CompleteOnWork = true;
    uint32_t Payload = 0xC0FFEE;
    int Cleanups = 0;

    // NOLINTNEXTLINE(bugprone-exception-escape): a test provider; recording an op only allocates.
    static int32_t Call(AsyncOp op, const AsyncProviderData* data) noexcept
    {
        auto* self = static_cast<Provider*>(data->Context);
        self->Ops.push_back(op);
        switch (op)
        {
        case AsyncOp::Begin:
            return AsyncSchedule(data->Async, 0);
        case AsyncOp::DoWork:
            if (!self->CompleteOnWork)
            {
                return kPending;
            }
            AsyncComplete(data->Async, kOk, sizeof(self->Payload));
            return kOk;
        case AsyncOp::GetResult:
            std::memcpy(data->Buffer, &self->Payload, sizeof(self->Payload));
            return kOk;
        case AsyncOp::Cancel:
            return kOk;
        case AsyncOp::Cleanup:
            ++self->Cleanups;
            return kOk;
        }
        return kOk;
    }
};

const int kIdentity = 0;
} // namespace

TEST_CASE("XAsync calls run their work on the queue and return a result", "[gdk][xasync]")
{
    const Queue queue(Mode::Manual, Mode::Manual);
    Provider provider;
    struct Completed
    {
        std::atomic<int> Count{0};
        int32_t Status = 0;
    } completed;
    AsyncBlock block{};
    block.Queue = queue.Get();
    block.Context = &completed;
    block.Callback = [](AsyncBlock* async)
    {
        auto* state = static_cast<Completed*>(async->Context);
        state->Status = AsyncGetStatus(async, false);
        ++state->Count;
    };

    REQUIRE(AsyncBegin(&block, &provider, &kIdentity, "Test", &Provider::Call) == kOk);
    CHECK(AsyncGetStatus(&block, false) == kPending);
    size_t size = 0;
    CHECK(AsyncGetResultSize(&block, &size) == kPending);

    REQUIRE(TaskQueueDispatch(queue.Get(), Port::Work, 0)); // DoWork.
    CHECK(AsyncGetStatus(&block, false) == kOk);
    CHECK(completed.Count == 0); // The completion routine runs on the completion port.
    REQUIRE(TaskQueueDispatch(queue.Get(), Port::Completion, 0));
    CHECK(completed.Count == 1);
    CHECK(completed.Status == kOk);

    REQUIRE(AsyncGetResultSize(&block, &size) == kOk);
    CHECK(size == 4);
    uint32_t value = 0;
    size_t used = 0;
    CHECK(AsyncGetResult(&block, &kIdentity, 2, &value, &used) == kInsufficientBuffer);
    CHECK(AsyncGetResult(&block, nullptr, sizeof(value), &value, &used) == kInvalidArgument); // Wrong identity.
    CHECK(provider.Cleanups == 0);
    REQUIRE(AsyncGetResult(&block, &kIdentity, sizeof(value), &value, &used) == kOk);
    CHECK(value == 0xC0FFEE);
    CHECK(used == 4);
    CHECK(provider.Cleanups == 1);
    CHECK(provider.Ops == std::vector<AsyncOp>{AsyncOp::Begin, AsyncOp::DoWork, AsyncOp::GetResult, AsyncOp::Cleanup});

    // The block no longer belongs to the call, but remembers how it ended.
    CHECK(AsyncGetStatus(&block, false) == kOk);
    CHECK(AsyncGetResult(&block, &kIdentity, sizeof(value), &value, &used) == kNotSupported);
}

TEST_CASE("Canceling an XAsync call ends it with E_ABORT", "[gdk][xasync]")
{
    const Queue queue(Mode::Manual, Mode::Immediate);
    Provider provider;
    provider.CompleteOnWork = false;
    AsyncBlock block{};
    block.Queue = queue.Get();
    REQUIRE(AsyncBegin(&block, &provider, nullptr, nullptr, &Provider::Call) == kOk);
    REQUIRE(TaskQueueDispatch(queue.Get(), Port::Work, 0));
    CHECK(AsyncGetStatus(&block, false) == kPending);

    AsyncCancel(&block);
    CHECK(AsyncGetStatus(&block, false) == kAbort);
    size_t size = 0;
    CHECK(AsyncGetResultSize(&block, &size) == kAbort);
    CHECK(provider.Ops.at(2) == AsyncOp::Cancel);
    CHECK(provider.Cleanups == 1);
    AsyncCancel(&block); // Already finished: nothing happens.
    CHECK(provider.Cleanups == 1);
}

TEST_CASE("A failing Begin ends the call at once", "[gdk][xasync]")
{
    const Queue queue(Mode::Manual, Mode::Manual);
    struct Failing
    {
        int Cleanups = 0;
    } failing;
    const auto provider = [](AsyncOp op, const AsyncProviderData* data) noexcept -> int32_t
    {
        if (op == AsyncOp::Cleanup)
        {
            ++static_cast<Failing*>(data->Context)->Cleanups;
        }
        return op == AsyncOp::Begin ? kInvalidArgument : kOk;
    };
    AsyncBlock block{};
    block.Queue = queue.Get();
    CHECK(AsyncBegin(&block, &failing, nullptr, nullptr, provider) == kInvalidArgument);
    CHECK(failing.Cleanups == 1);
    CHECK_FALSE(TaskQueueDispatch(queue.Get(), Port::Work, 0));
}

TEST_CASE("XAsyncRun runs work on a thread pool queue and can be waited on", "[gdk][xasync]")
{
    const Queue queue(Mode::ThreadPool, Mode::ThreadPool);
    AsyncBlock block{};
    block.Queue = queue.Get();
    static std::atomic<DWORD> workThread{0};
    const auto work = [](AsyncBlock* /*async*/) noexcept -> int32_t
    {
        workThread = GetCurrentThreadId();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        return std::bit_cast<int32_t>(0x8000'4005U);
    };
    REQUIRE(AsyncRun(&block, work) == kOk);
    CHECK(AsyncGetStatus(&block, true) == std::bit_cast<int32_t>(0x8000'4005U));
    CHECK(workThread != GetCurrentThreadId());
}

TEST_CASE("XGameRuntime and XSystem report the running title", "[gdk][runtime]")
{
    ShimRegistry shims;
    REQUIRE(RegisterGameRuntimeShims(shims));
    const auto shim = [&shims]<typename Function>(std::string_view name, Function* /*type*/)
    {
        const auto resolved = shims.Resolve("XGameRuntime.dll", name);
        REQUIRE(resolved.has_value());
        return FromShimProc<Function>(resolved->Export->Proc);
    };
    auto* const initialize = shim("XGameRuntimeInitialize", static_cast<int32_t (*)()>(nullptr));
    auto* const available = shim("XGameRuntimeIsFeatureAvailable", static_cast<bool (*)(uint32_t)>(nullptr));
    auto* const titleId = shim("XGameGetXboxTitleId", static_cast<int32_t (*)(uint32_t*)>(nullptr));
    auto* const device = shim("XSystemGetDeviceType", static_cast<uint32_t (*)()>(nullptr));
    auto* const consoleId = shim("XSystemGetConsoleId", static_cast<int32_t (*)(size_t, char*, size_t*)>(nullptr));
    auto* const sandbox =
        shim("XSystemGetXboxLiveSandboxId", static_cast<int32_t (*)(size_t, char*, size_t*)>(nullptr));
    CHECK(shims.Resolve("xgameruntime.dll", "XTaskQueueCreate").has_value());
    CHECK(shims.Resolve("xgameruntime.dll", "XAsyncRun").has_value());

    CHECK(initialize() == kOk);
    CHECK(available(16));       // XTaskQueue
    CHECK(available(2));        // XAsync
    CHECK_FALSE(available(18)); // XUser

    SetGameRuntimeTitle({.TitleId = std::nullopt, .Device = DeviceType::Unknown});
    uint32_t id = 0;
    CHECK(titleId(&id) == std::bit_cast<int32_t>(0x8007'0490U));
    SetGameRuntimeTitle({.TitleId = ParseTitleId("0x1A2B3C4D"), .Device = DeviceForFamily("scarlett")});
    CHECK(titleId(&id) == kOk);
    CHECK(id == 0x1A2B'3C4DU);
    CHECK(device() == 0x07);

    std::array<char, 64> text{};
    size_t used = 0;
    CHECK(consoleId(8, text.data(), &used) == kInsufficientBuffer);
    REQUIRE(consoleId(text.size(), text.data(), &used) == kOk);
    CHECK(std::string(text.data()) == "00000000.00000000.00000000.00000000.00");
    CHECK(used == 39);
    REQUIRE(sandbox(text.size(), text.data(), &used) == kOk);
    CHECK(std::string(text.data()) == "RETAIL");
    SetGameRuntimeTitle({});
}

TEST_CASE("Title ids and device families parse from MicrosoftGame.config", "[gdk][runtime]")
{
    CHECK(ParseTitleId("1A2B3C4D") == std::optional<uint32_t>(0x1A2B'3C4D));
    CHECK(ParseTitleId("0xff") == std::optional<uint32_t>(0xFF));
    CHECK_FALSE(ParseTitleId("").has_value());
    CHECK_FALSE(ParseTitleId("123456789").has_value());
    CHECK_FALSE(ParseTitleId("12G4").has_value());
    CHECK(DeviceForFamily("Scarlett") == DeviceType::XboxScarlettAnaconda);
    CHECK(DeviceForFamily("XboxOne") == DeviceType::XboxOne);
    CHECK(DeviceForFamily("PC") == DeviceType::Pc);
    CHECK(DeviceForFamily("Toaster") == DeviceType::Unknown);
}

TEST_CASE("The runtime's look-up entry points hand out recording interfaces", "[gdk][runtime]")
{
    OpenEra::Core::Logger log;
    StubRegistry stubs(log);
    ShimRegistry shims;
    REQUIRE(RegisterGameRuntimeShims(shims, &stubs));
    const auto shim = [&shims]<typename Function>(std::string_view name, Function* /*type*/)
    {
        const auto resolved = shims.Resolve("xgameruntime.dll", name);
        REQUIRE(resolved.has_value());
        return FromShimProc<Function>(resolved->Export->Proc);
    };
    auto* const initialize =
        shim("InitializeApiImplEx2", static_cast<int32_t (*)(uint64_t, uint64_t, uint32_t, void*)>(nullptr));
    auto* const query = shim("QueryApiImpl", static_cast<int32_t (*)(const GUID*, const GUID*, void**)>(nullptr));

    // Called with two version-like values and flags before the title's first runtime call.
    CHECK(initialize(0x6336'0000'2712, 0x65F4'0000'25BD, 2, nullptr) == kOk);
    CHECK(stubs.GetHitCount(StubKind::GameCoreApi, "xgameruntime.dll", "InitializeApiImplEx2") == 1);

    // One interface per (API, interface) pair, the same one each time it's asked for.
    const GUID kApi = std::bit_cast<GUID>(MakeGuid(0x0123'4567, 0x89AB, 0xCDEF, {0, 1, 2, 3, 4, 5, 6, 7}));
    const GUID kOther = std::bit_cast<GUID>(MakeGuid(0x7654'3210, 0xBA98, 0xFEDC, {7, 6, 5, 4, 3, 2, 1, 0}));
    void* first = nullptr;
    void* again = nullptr;
    void* other = nullptr;
    REQUIRE(query(&kApi, &kApi, &first) == kOk);
    REQUIRE(query(&kApi, &kApi, &again) == kOk);
    REQUIRE(query(&kApi, &kOther, &other) == kOk);
    CHECK(first != nullptr);
    CHECK(first == again);
    CHECK(other != first);
    CHECK(query(&kApi, &kApi, nullptr) != kOk);

    // Unmapped slots record their arguments and report E_NOTIMPL.
    using Slot = int32_t (*)(void*, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
    const auto* const vtable = *static_cast<Slot* const*>(first);
    CHECK(vtable[5](first, 1, 2, 3, 4, 5) ==
          std::bit_cast<int32_t>(0x8000'4001U)); // NOLINT(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    CHECK(stubs.GetHitCount(StubKind::GameCoreApi, "xgameruntime.dll",
                            "api {01234567-89AB-CDEF-0001-020304050607}::slot005") == 1);
}

TEST_CASE("Mapped runtime interface slots reach OpenEra's implementations", "[gdk][runtime]")
{
    ShimRegistry shims;
    REQUIRE(RegisterGameRuntimeShims(shims));
    const auto resolved = shims.Resolve("xgameruntime.dll", "QueryApiImpl");
    REQUIRE(resolved.has_value());
    auto* const query = FromShimProc<int32_t(const GUID*, const GUID*, void**)>(resolved->Export->Proc);
    const auto open = [query](const GUID& api, const GUID& id)
    {
        void* object = nullptr;
        REQUIRE(query(&api, &id, &object) == kOk);
        return object;
    };
    // The interface method at a slot, called the way the title calls it.
    const auto method = []<typename Function>(void* object, size_t slot)
    {
        using Method = void (*)();
        const auto* const vtable = *static_cast<Method* const*>(object);
        return reinterpret_cast<Function*>(
            vtable
                [slot]); // NOLINT(cppcoreguidelines-pro-type-reinterpret-cast,cppcoreguidelines-pro-bounds-pointer-arithmetic)
    };

    const GUID kCore =
        std::bit_cast<GUID>(MakeGuid(0x073B'7DCB, 0x1FCF, 0x4030, {0x94, 0xBE, 0xE3, 0xC9, 0xEB, 0x62, 0x34, 0x28}));
    void* const core = open(kCore, kCore);

    // XTaskQueueCreate (12), XTaskQueueSubmitCallback (18), XTaskQueueDispatch (16),
    // XTaskQueueTerminate (22) and XTaskQueueCloseHandle (17).
    TaskQueueHandle queue = nullptr;
    REQUIRE(method.operator()<int32_t(void*, Mode, Mode, TaskQueueHandle*)>(core, 12)(core, Mode::Manual, Mode::Manual,
                                                                                      &queue) == kOk);
    std::atomic<int> ran{0};
    const auto count = [](void* context, bool /*canceled*/) { static_cast<std::atomic<int>*>(context)->fetch_add(1); };
    REQUIRE(method.operator()<int32_t(void*, TaskQueueHandle, Port, void*, TaskQueueCallback*)>(core, 18)(
                core, queue, Port::Work, &ran, count) == kOk);
    CHECK(method.operator()<bool(void*, TaskQueueHandle, Port, uint32_t)>(core, 16)(core, queue, Port::Work, 0));
    CHECK(ran.load() == 1);
    REQUIRE(method.operator()<int32_t(void*, TaskQueueHandle, bool, void*, TaskQueueTerminatedCallback*)>(core, 22)(
                core, queue, true, nullptr, nullptr) == kOk);
    method.operator()<void(void*, TaskQueueHandle)>(core, 17)(core, queue);

    // XThreadIsTimeSensitive (30) and XThreadSetTimeSensitive (27): per thread, off at first.
    CHECK_FALSE(method.operator()<bool(void*)>(core, 30)(core));
    CHECK(method.operator()<int32_t(void*, bool)>(core, 27)(core, true) == kOk);
    CHECK(method.operator()<bool(void*)>(core, 30)(core));
    std::thread([&] { CHECK_FALSE(method.operator()<bool(void*)>(core, 30)(core)); }).join();
    CHECK(method.operator()<int32_t(void*, bool)>(core, 27)(core, false) == kOk);

    // XSystemGetAnalyticsInfo (3): fills the caller's structure and returns it.
    const GUID kSystem =
        std::bit_cast<GUID>(MakeGuid(0xB884'675D, 0xB738, 0x4A9C, {0x81, 0x5D, 0x9A, 0x9A, 0x1E, 0x0C, 0x6C, 0x9B}));
    void* const system = open(kSystem, kSystem);
    struct Analytics
    {
        std::array<uint16_t, 4> OsVersion;
        std::array<uint16_t, 4> HostingOsVersion;
        std::array<char, 64> Family;
        std::array<char, 64> Form;
    } analytics{};
    SetGameRuntimeTitle({.TitleId = std::nullopt, .Device = DeviceType::XboxScarlettAnaconda});
    CHECK(method.operator()<Analytics*(void*, Analytics*)>(system, 3)(system, &analytics) == &analytics);
    CHECK(analytics.OsVersion.at(0) >= 10);
    CHECK(std::string(analytics.Family.data()) == "Windows.Xbox");
    CHECK(std::string(analytics.Form.data()) == "Xbox Series X");
    SetGameRuntimeTitle({});

    // XSystemGetConsoleId (3) and XSystemGetXboxLiveSandboxId (4).
    const GUID kSystemIds =
        std::bit_cast<GUID>(MakeGuid(0xE349'BD1A, 0xFC20, 0x4E40, {0xB9, 0x9C, 0x41, 0x78, 0xCC, 0x6B, 0x40, 0x9F}));
    const GUID kSystemIdsInterface =
        std::bit_cast<GUID>(MakeGuid(0x1861'CF2E, 0xE18B, 0x4834, {0xA9, 0xF5, 0xB4, 0xA4, 0xE6, 0xEF, 0xB4, 0xCF}));
    void* const ids = open(kSystemIds, kSystemIdsInterface);
    std::array<char, 64> text{};
    size_t used = 0;
    using GetText = int32_t(void*, size_t, char*, size_t*);
    REQUIRE(method.operator()<GetText>(ids, 3)(ids, 39, text.data(), &used) == kOk);
    CHECK(used == 39);
    REQUIRE(method.operator()<GetText>(ids, 4)(ids, 16, text.data(), &used) == kOk);
    CHECK(std::string(text.data()) == "RETAIL");

    // XGameGetXboxTitleId (3): not found while the title has none.
    const GUID kGame =
        std::bit_cast<GUID>(MakeGuid(0x973A'344E, 0x24BF, 0x4D0F, {0x84, 0x57, 0x56, 0xC5, 0x34, 0x89, 0x2B, 0x29}));
    const GUID kGameInterface =
        std::bit_cast<GUID>(MakeGuid(0x2549'F142, 0x6419, 0x4A06, {0x97, 0xB5, 0x93, 0x1A, 0xAB, 0x7C, 0x2F, 0x34}));
    void* const game = open(kGame, kGameInterface);
    uint32_t titleId = 0;
    CHECK(method.operator()<int32_t(void*, uint32_t*)>(game, 3)(game, &titleId) ==
          std::bit_cast<int32_t>(0x8007'0490U));

    // XPackageGetUserLocale (11): a locale name such as "en-US".
    const GUID kPackage =
        std::bit_cast<GUID>(MakeGuid(0xAF40'6016, 0xE850, 0x4AA8, {0xA8, 0x8D, 0x2F, 0x3D, 0xCB, 0x9D, 0xAC, 0x7E}));
    const GUID kPackageInterface =
        std::bit_cast<GUID>(MakeGuid(0x0B9D'556E, 0xAB70, 0x43F4, {0xBA, 0xA0, 0x99, 0x99, 0xAC, 0x4C, 0xB0, 0x40}));
    void* const package = open(kPackage, kPackageInterface);
    std::array<char, 85> locale{};
    REQUIRE(method.operator()<int32_t(void*, size_t, char*)>(package, 11)(package, locale.size(), locale.data()) ==
            kOk);
    CHECK(std::string(locale.data()).size() >= 2);
    CHECK(method.operator()<int32_t(void*, size_t, char*)>(package, 11)(package, 1, locale.data()) ==
          std::bit_cast<int32_t>(0x8007'007AU));

    // XNetworkingGetConnectivityHint (15): the network is initialized; the level and cost are the host's.
    const GUID kNetworking =
        std::bit_cast<GUID>(MakeGuid(0x37E5'6907, 0x2F10, 0x41E8, {0xB7, 0x2F, 0x36, 0xED, 0xB1, 0x85, 0x33, 0x1A}));
    const GUID kNetworkingInterface =
        std::bit_cast<GUID>(MakeGuid(0xBF23'46B2, 0x39AF, 0x4658, {0xB5, 0xEA, 0x44, 0x71, 0x3C, 0x7E, 0x83, 0xB3}));
    void* const networking = open(kNetworking, kNetworkingInterface);
    struct ConnectivityHint
    {
        uint32_t Level;
        uint32_t Cost;
        uint32_t IanaInterfaceType;
        bool NetworkInitialized;
        bool ApproachingDataLimit;
        bool OverDataLimit;
        bool Roaming;
    } hint{};
    static_assert(sizeof(ConnectivityHint) == 16);
    REQUIRE(method.operator()<int32_t(void*, ConnectivityHint*)>(networking, 15)(networking, &hint) == kOk);
    CHECK(hint.NetworkInitialized);
    CHECK(hint.Level <= 4);
    CHECK(hint.Cost <= 3);
    CHECK(method.operator()<int32_t(void*, ConnectivityHint*)>(networking, 15)(networking, nullptr) ==
          std::bit_cast<int32_t>(0x8000'4003U));
}

TEST_CASE("GameInputCreate gives the host's GameInput, by name and by the console's ordinal", "[gdk][gameinput]")
{
    ShimRegistry shims;
    REQUIRE(RegisterGameRuntimeShims(shims));
    const auto byName = shims.Resolve("GameInput.dll", "GameInputCreate");
    const auto byOrdinal = shims.Resolve("gameinput", uint16_t{1});
    REQUIRE(byName.has_value());
    REQUIRE(byOrdinal.has_value());
    CHECK(byName->Export->Proc == byOrdinal->Export->Proc);

    using Create = HRESULT WINAPI(IUnknown**);
    auto* const create = FromShimProc<Create>(byName->Export->Proc);
    CHECK(create(nullptr) == E_POINTER);
    IUnknown* gameInput = nullptr;
    const HRESULT result = create(&gameInput);
    if (LoadLibraryExW(L"GameInput.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32) == nullptr)
    {
        CHECK(result == E_NOTIMPL);
        CHECK(gameInput == nullptr);
        return;
    }
    REQUIRE(SUCCEEDED(result));
    REQUIRE(gameInput != nullptr);
    gameInput->Release();
}

TEST_CASE("The DirectStorage factory opens files and makes queues", "[gdk][storage]")
{
    ShimRegistry shims;
    REQUIRE(RegisterGameRuntimeShims(shims));
    const auto resolved = shims.Resolve("XCRDAPI.dll", "DStorageGetFactory");
    REQUIRE(resolved.has_value());
    using GetFactory = HRESULT WINAPI(const GUID*, void**);
    auto* const getFactory = FromShimProc<GetFactory>(resolved->Export->Proc);
    // The interface a retail title asks for.
    constexpr GUID kFactoryX{.Data1 = 0x62959D11,
                             .Data2 = 0xD45F,
                             .Data3 = 0x4884,
                             .Data4 = {0xA0, 0xA3, 0xF7, 0x86, 0x2E, 0xA2, 0x43, 0xAE}};
    void* factory = nullptr;
    REQUIRE(getFactory(&kFactoryX, &factory) == S_OK);
    REQUIRE(factory != nullptr);

    using Method = void (*)();
    // NOLINTBEGIN(cppcoreguidelines-pro-bounds-pointer-arithmetic): vtable slots
    const auto slot = [](void* object, size_t index) { return (*static_cast<Method* const*>(object))[index]; };
    using SetStaging = HRESULT STDMETHODCALLTYPE(void*, uint32_t);
    CHECK(FromShimProc<SetStaging>(slot(factory, 8))(factory, 0x200'0000) == S_OK);

    using OpenFile = HRESULT STDMETHODCALLTYPE(void*, const wchar_t*, const GUID*, void**);
    std::array<wchar_t, MAX_PATH> self{};
    REQUIRE(GetModuleFileNameW(nullptr, self.data(), MAX_PATH) != 0);
    void* file = nullptr;
    CHECK(FromShimProc<OpenFile>(slot(factory, 4))(factory, self.data(), &kFactoryX, &file) == S_OK);
    CHECK(file != nullptr);
    void* missing = nullptr;
    CHECK(FAILED(FromShimProc<OpenFile>(slot(factory, 4))(factory, L"Z:\\no\\such\\file.rpf", &kFactoryX, &missing)));
    CHECK(missing == nullptr);

    using CreateQueue = HRESULT STDMETHODCALLTYPE(void*, const void*, const GUID*, void**);
    const std::array<uint64_t, 4> description{0, 0x3F, 0, 1};
    void* queue = nullptr;
    CHECK(FromShimProc<CreateQueue>(slot(factory, 10))(factory, description.data(), &kFactoryX, &queue) == S_OK);
    REQUIRE(queue != nullptr);

    // factory 5: a status array; the queue's requests complete in order, and the status entry after them.
    using CreateStatusArray = HRESULT STDMETHODCALLTYPE(void*, uint32_t, const char*, const GUID*, void**);
    void* statuses = nullptr;
    REQUIRE(FromShimProc<CreateStatusArray>(slot(factory, 5))(factory, 2, "test", &kFactoryX, &statuses) == S_OK);
    REQUIRE(statuses != nullptr);
    struct Request
    {
        uint64_t Options;
        void* Destination;
        uint64_t PageOffset;
        uint32_t DestinationSize;
        const void* Source;
        uint64_t Offset;
        uint32_t SourceSize;
        uint32_t IntermediateSize;
        uint64_t Tag;
        const char* Name;
    };
    static_assert(sizeof(Request) == 0x48);
    constexpr uint64_t kZlib = 1;
    constexpr uint64_t kMemorySource = uint64_t{1} << 22;
    // "hello", zlib-compressed, from memory.
    const std::array<uint8_t, 13> hello{0x78, 0x9C, 0xCB, 0x48, 0xCD, 0xC9, 0xC9, 0x07, 0x00, 0x06, 0x2C, 0x02, 0x15};
    std::array<char, 8> inflated{};
    const Request zlib{.Options = kZlib | kMemorySource,
                       .Destination = inflated.data(),
                       .PageOffset = 0,
                       .DestinationSize = static_cast<uint32_t>(inflated.size()),
                       .Source = hello.data(),
                       .Offset = 0,
                       .SourceSize = static_cast<uint32_t>(hello.size()),
                       .IntermediateSize = 0,
                       .Tag = 0,
                       .Name = nullptr};
    // The first two bytes of this executable, from the file opened above.
    std::array<char, 2> header{};
    const Request read{.Options = 0,
                       .Destination = header.data(),
                       .PageOffset = 0,
                       .DestinationSize = static_cast<uint32_t>(header.size()),
                       .Source = file,
                       .Offset = 0,
                       .SourceSize = static_cast<uint32_t>(header.size()),
                       .IntermediateSize = 0,
                       .Tag = 0,
                       .Name = nullptr};
    using EnqueueRequest = void STDMETHODCALLTYPE(void*, const Request*);
    using EnqueueStatus = void STDMETHODCALLTYPE(void*, void*, uint32_t);
    using Submit = void STDMETHODCALLTYPE(void*);
    using IsComplete = bool STDMETHODCALLTYPE(void*, uint32_t);
    using StatusResult = HRESULT STDMETHODCALLTYPE(void*, uint32_t);
    FromShimProc<EnqueueRequest>(slot(queue, 3))(queue, &zlib);
    FromShimProc<EnqueueRequest>(slot(queue, 3))(queue, &read);
    FromShimProc<EnqueueStatus>(slot(queue, 4))(queue, statuses, 0);
    CHECK_FALSE(FromShimProc<IsComplete>(slot(statuses, 3))(statuses, 0)); // Not submitted yet.
    FromShimProc<Submit>(slot(queue, 6))(queue);
    for (int wait = 0; wait < 2000 && !FromShimProc<IsComplete>(slot(statuses, 3))(statuses, 0); ++wait)
    {
        Sleep(1);
    }
    REQUIRE(FromShimProc<IsComplete>(slot(statuses, 3))(statuses, 0));
    CHECK(FromShimProc<StatusResult>(slot(statuses, 4))(statuses, 0) == S_OK);
    CHECK(std::string_view(inflated.data(), 5) == "hello");
    CHECK(std::string_view(header.data(), header.size()) == "MZ");

    // A request with options not handled yet fails its status entry.
    constexpr uint64_t kBcPack = uint64_t{7} << 1;
    Request packed = zlib;
    packed.Options = kBcPack | kMemorySource;
    FromShimProc<EnqueueRequest>(slot(queue, 3))(queue, &packed);
    FromShimProc<EnqueueStatus>(slot(queue, 4))(queue, statuses, 1);
    FromShimProc<Submit>(slot(queue, 6))(queue);
    for (int wait = 0; wait < 2000 && !FromShimProc<IsComplete>(slot(statuses, 3))(statuses, 1); ++wait)
    {
        Sleep(1);
    }
    CHECK(FromShimProc<StatusResult>(slot(statuses, 4))(statuses, 1) == E_NOTIMPL);
    FromShimProc<Submit>(slot(queue, 8))(queue); // Close.
    // NOLINTEND(cppcoreguidelines-pro-bounds-pointer-arithmetic)
}
