#include "DeviceDiagnostics.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <format>
#include <iterator>
#include <map>
#include <mutex>
#include <optional>
#include <ranges>
#include <span>
#include <string_view>
#include <tuple>

#include <Windows.h>
#include <d3d12.h>
#include <d3d12sdklayers.h>
#include <wrl/client.h>

#include "Core/Logger.h"

namespace OpenEra::Graphics
{
namespace
{
using Microsoft::WRL::ComPtr;

// Commands shown before the one a list stopped at, and from it on.
constexpr uint32_t kBefore = 4;
constexpr uint32_t kFrom = 6;

std::string_view NameOf(D3D12_AUTO_BREADCRUMB_OP op) noexcept
{
    switch (op)
    {
    case D3D12_AUTO_BREADCRUMB_OP_SETMARKER:
        return "SetMarker";
    case D3D12_AUTO_BREADCRUMB_OP_BEGINEVENT:
        return "BeginEvent";
    case D3D12_AUTO_BREADCRUMB_OP_ENDEVENT:
        return "EndEvent";
    case D3D12_AUTO_BREADCRUMB_OP_DRAWINSTANCED:
        return "DrawInstanced";
    case D3D12_AUTO_BREADCRUMB_OP_DRAWINDEXEDINSTANCED:
        return "DrawIndexedInstanced";
    case D3D12_AUTO_BREADCRUMB_OP_EXECUTEINDIRECT:
        return "ExecuteIndirect";
    case D3D12_AUTO_BREADCRUMB_OP_DISPATCH:
        return "Dispatch";
    case D3D12_AUTO_BREADCRUMB_OP_COPYBUFFERREGION:
        return "CopyBufferRegion";
    case D3D12_AUTO_BREADCRUMB_OP_COPYTEXTUREREGION:
        return "CopyTextureRegion";
    case D3D12_AUTO_BREADCRUMB_OP_COPYRESOURCE:
        return "CopyResource";
    case D3D12_AUTO_BREADCRUMB_OP_COPYTILES:
        return "CopyTiles";
    case D3D12_AUTO_BREADCRUMB_OP_RESOLVESUBRESOURCE:
        return "ResolveSubresource";
    case D3D12_AUTO_BREADCRUMB_OP_CLEARRENDERTARGETVIEW:
        return "ClearRenderTargetView";
    case D3D12_AUTO_BREADCRUMB_OP_CLEARUNORDEREDACCESSVIEW:
        return "ClearUnorderedAccessView";
    case D3D12_AUTO_BREADCRUMB_OP_CLEARDEPTHSTENCILVIEW:
        return "ClearDepthStencilView";
    case D3D12_AUTO_BREADCRUMB_OP_RESOURCEBARRIER:
        return "ResourceBarrier";
    case D3D12_AUTO_BREADCRUMB_OP_EXECUTEBUNDLE:
        return "ExecuteBundle";
    case D3D12_AUTO_BREADCRUMB_OP_PRESENT:
        return "Present";
    case D3D12_AUTO_BREADCRUMB_OP_RESOLVEQUERYDATA:
        return "ResolveQueryData";
    case D3D12_AUTO_BREADCRUMB_OP_BEGINSUBMISSION:
        return "BeginSubmission";
    case D3D12_AUTO_BREADCRUMB_OP_ENDSUBMISSION:
        return "EndSubmission";
    case D3D12_AUTO_BREADCRUMB_OP_WRITEBUFFERIMMEDIATE:
        return "WriteBufferImmediate";
    case D3D12_AUTO_BREADCRUMB_OP_SETPIPELINESTATE1:
        return "SetPipelineState1";
    case D3D12_AUTO_BREADCRUMB_OP_DISPATCHMESH:
        return "DispatchMesh";
    case D3D12_AUTO_BREADCRUMB_OP_BARRIER:
        return "Barrier";
    case D3D12_AUTO_BREADCRUMB_OP_BEGIN_COMMAND_LIST:
        return "BeginCommandList";
    default:
        return {};
    }
}

bool IsWork(D3D12_AUTO_BREADCRUMB_OP op) noexcept
{
    switch (op)
    {
    case D3D12_AUTO_BREADCRUMB_OP_DRAWINSTANCED:
    case D3D12_AUTO_BREADCRUMB_OP_DRAWINDEXEDINSTANCED:
    case D3D12_AUTO_BREADCRUMB_OP_EXECUTEINDIRECT:
    case D3D12_AUTO_BREADCRUMB_OP_DISPATCH:
    case D3D12_AUTO_BREADCRUMB_OP_DISPATCHMESH:
        return true;
    default:
        return false;
    }
}

// Each list's last few recordings, newest last: a list is often reset and recorded again before the GPU runs it.
constexpr size_t kRecordings = 8;
using Recording = std::vector<std::wstring>;
struct Work
{
    std::mutex Lock;
    std::map<const void*, std::deque<Recording>> Lists;
};

Work& Noted() noexcept // NOLINT(bugprone-exception-escape): an empty map and mutex are made without allocating.
{
    static Work work;
    return work;
}

// The shaders of a list's `ordinal`th draw or dispatch, from its newest recording with `total` of them.
std::optional<std::string> NotedWork(const void* list, std::ptrdiff_t ordinal, std::ptrdiff_t total);

std::string Describe(D3D12_AUTO_BREADCRUMB_OP op)
{
    const auto name = NameOf(op);
    return name.empty() ? std::format("op {}", static_cast<int>(op)) : std::string(name);
}

[[gsl::suppress("type.1")]] std::string Narrow(const wchar_t* text)
{
    std::string out;
    if (text == nullptr)
    {
        return out;
    }
    for (const wchar_t character : std::wstring_view(text))
    {
        out += character < 0x80 ? static_cast<char>(character) : '?';
    }
    return out;
}

// A node's list or queue: its debug name if it has one, else its address.
template <typename Object>
std::string NameOf(const char* nameA, const wchar_t* nameW, const Object* object)
{
    if (nameA != nullptr && *nameA != '\0')
    {
        return nameA;
    }
    if (nameW != nullptr && *nameW != L'\0')
    {
        return Narrow(nameW);
    }
    return std::format("{:#x}", std::bit_cast<uintptr_t>(object));
}

[[gsl::suppress("bounds.1")]] void DescribeBreadcrumbs(ID3D12DeviceRemovedExtendedData1& dred,
                                                       std::vector<std::string>& lines)
{
    D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT1 output{};
    if (FAILED(dred.GetAutoBreadcrumbsOutput1(&output)))
    {
        lines.emplace_back("no breadcrumbs: removal data is off (set OPENERA_DRED)");
        return;
    }
    size_t unfinished = 0;
    for (const auto* node = output.pHeadAutoBreadcrumbNode; node != nullptr; node = node->pNext)
    {
        if (node->pLastBreadcrumbValue == nullptr || node->pCommandHistory == nullptr)
        {
            continue;
        }
        const uint32_t done = *node->pLastBreadcrumbValue;
        const uint32_t count = node->BreadcrumbCount;
        if (done >= count)
        {
            continue;
        }
        ++unfinished;
        lines.push_back(std::format(
            "list {} on queue {}: {} of {} commands done",
            NameOf(node->pCommandListDebugNameA, node->pCommandListDebugNameW, node->pCommandList),
            NameOf(node->pCommandQueueDebugNameA, node->pCommandQueueDebugNameW, node->pCommandQueue), done, count));
        const std::span history(node->pCommandHistory, count);
        const std::span contexts(node->pBreadcrumbContexts, node->BreadcrumbContextsCount);
        const uint32_t first = done > kBefore ? done - kBefore : 0;
        const uint32_t last = std::min(count, done + kFrom);
        for (uint32_t index = first; index < last; ++index)
        {
            std::string line =
                std::format("  {}{} {}", index == done ? "> " : "  ", index, Describe(history.subspan(index).front()));
            if (index == done && IsWork(history.subspan(index).front()))
            {
                const auto before = history.first(index);
                const auto ordinal = std::ranges::count_if(before, IsWork);
                const auto total = std::ranges::count_if(history, IsWork);
                if (const auto shaders = NotedWork(node->pCommandList, ordinal, total))
                {
                    line += " [" + *shaders + "]";
                }
            }
            for (const auto& context : contexts)
            {
                if (context.BreadcrumbIndex == index && context.pContextString != nullptr)
                {
                    line += " (" + Narrow(context.pContextString) + ")";
                }
            }
            lines.push_back(std::move(line));
        }
    }
    if (unfinished == 0)
    {
        lines.emplace_back("every list with breadcrumbs finished");
    }
}

void DescribeAllocations(std::string_view what, const D3D12_DRED_ALLOCATION_NODE1* head,
                         std::vector<std::string>& lines)
{
    constexpr size_t kMost = 8;
    size_t shown = 0;
    for (const auto* node = head; node != nullptr && shown < kMost; node = node->pNext, ++shown)
    {
        lines.push_back(std::format("  {}: type {} {}", what, static_cast<int>(node->AllocationType),
                                    NameOf(node->ObjectNameA, node->ObjectNameW, node->pObject)));
    }
}

void DescribePageFault(ID3D12DeviceRemovedExtendedData1& dred, std::vector<std::string>& lines)
{
    D3D12_DRED_PAGE_FAULT_OUTPUT1 fault{};
    if (FAILED(dred.GetPageFaultAllocationOutput1(&fault)))
    {
        return;
    }
    if (fault.PageFaultVA == 0)
    {
        lines.emplace_back("no page fault");
        return;
    }
    lines.push_back(std::format("page fault at GPU address {:#x}", fault.PageFaultVA));
    DescribeAllocations("there", fault.pHeadExistingAllocationNode, lines);
    DescribeAllocations("freed there", fault.pHeadRecentFreedAllocationNode, lines);
}

// An environment setting's value, if it's set.
std::optional<std::string> Setting(const char* name) noexcept
{
    constexpr DWORD kLongest = 16;
    std::array<char, kLongest> value{};
    const DWORD length = GetEnvironmentVariableA(name, value.data(), kLongest);
    if (length == 0 || length >= value.size())
    {
        return std::nullopt;
    }
    try
    {
        return std::string(value.data(), length);
    }
    catch (...)
    {
        return std::nullopt;
    }
}

// The debug layer's messages, warnings and worse, the first kMost of each ID so a frame's repeats don't flood.
[[gsl::suppress("f.6")]] void CALLBACK LogMessage(D3D12_MESSAGE_CATEGORY /*category*/, D3D12_MESSAGE_SEVERITY severity,
                                                  D3D12_MESSAGE_ID id, LPCSTR description, void* /*context*/) noexcept
{
    constexpr uint32_t kMost = 4;
    if (severity > D3D12_MESSAGE_SEVERITY_WARNING || description == nullptr)
    {
        return;
    }
    try
    {
        static std::mutex lock;
        static std::map<D3D12_MESSAGE_ID, uint32_t> seen;
        const std::scoped_lock guard(lock);
        if (++seen[id] > kMost)
        {
            return;
        }
        Core::DefaultLogger().Warn("Graphics: debug layer {}: {}", static_cast<int>(id), description);
    }
    catch (...) // NOLINT(bugprone-empty-catch): logging is best effort.
    {
    }
}
std::optional<std::string> NotedWork(const void* list, std::ptrdiff_t ordinal, std::ptrdiff_t total)
{
    Work& work = Noted();
    const std::scoped_lock lock(work.Lock);
    const auto found = work.Lists.find(list);
    if (found == work.Lists.end())
    {
        return std::nullopt;
    }
    const auto newestFirst = std::views::reverse(found->second);
    const auto match = std::ranges::find_if(newestFirst, [total](const Recording& recording)
                                            { return std::ssize(recording) == total; });
    if (match == newestFirst.end() || ordinal < 0 || ordinal >= total)
    {
        return std::nullopt;
    }
    const std::wstring& shaders = *std::next(match->begin(), ordinal);
    return shaders.empty() ? std::string("no native shaders") : Narrow(shaders.c_str());
}
} // namespace

[[gsl::suppress("f.6")]] void NoteWork(const void* list, std::wstring_view shaders) noexcept
{
    try
    {
        Work& work = Noted();
        const std::scoped_lock lock(work.Lock);
        auto& recordings = work.Lists[list];
        if (recordings.empty())
        {
            recordings.emplace_back();
        }
        recordings.back().emplace_back(shaders);
    }
    catch (...) // NOLINT(bugprone-empty-catch): only for diagnostics.
    {
    }
}

[[gsl::suppress("f.6")]] void ForgetWork(const void* list) noexcept
{
    try
    {
        Work& work = Noted();
        const std::scoped_lock lock(work.Lock);
        auto& recordings = work.Lists[list];
        recordings.emplace_back();
        while (recordings.size() > kRecordings)
        {
            recordings.pop_front();
        }
    }
    catch (...) // NOLINT(bugprone-empty-catch): only for diagnostics.
    {
    }
}

bool RemovalDataEnabled() noexcept
{
    static const bool kEnabled = Setting("OPENERA_DRED").has_value();
    return kEnabled;
}

[[gsl::suppress("f.6")]] void EnableDiagnostics() noexcept
{
    if (Setting("OPENERA_DRED"))
    {
        ComPtr<ID3D12DeviceRemovedExtendedDataSettings1> settings;
        if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&settings))))
        {
            settings->SetAutoBreadcrumbsEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
            settings->SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
            settings->SetBreadcrumbContextEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
        }
    }
    if (const auto debug = Setting("OPENERA_D3D_DEBUG"))
    {
        ComPtr<ID3D12Debug1> layer;
        if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&layer))))
        {
            layer->EnableDebugLayer();
            layer->SetEnableGPUBasedValidation(*debug == "gpu" ? TRUE : FALSE);
        }
    }
}

[[gsl::suppress("f.6")]] void WatchMessages(ID3D12Device& device) noexcept
{
    ComPtr<ID3D12InfoQueue1> queue;
    if (!Setting("OPENERA_D3D_DEBUG") || FAILED(device.QueryInterface(IID_PPV_ARGS(&queue))))
    {
        return;
    }
    // Breaking raises an exception into the title, which it doesn't expect.
    std::ignore = queue->SetBreakOnSeverity(D3D12_MESSAGE_SEVERITY_CORRUPTION, FALSE);
    std::ignore = queue->SetBreakOnSeverity(D3D12_MESSAGE_SEVERITY_ERROR, FALSE);
    DWORD cookie = 0;
    std::ignore = queue->RegisterMessageCallback(&LogMessage, D3D12_MESSAGE_CALLBACK_FLAG_NONE, nullptr, &cookie);
    // The callback holds no reference; the queue lives as long as the device.
}

std::vector<std::string> DescribeRemoval(ID3D12Device& device)
{
    std::vector<std::string> lines;
    const HRESULT reason = device.GetDeviceRemovedReason();
    if (SUCCEEDED(reason))
    {
        return lines;
    }
    lines.push_back(std::format("the desktop device was removed: {:#010x}", std::bit_cast<uint32_t>(reason)));
    ComPtr<ID3D12DeviceRemovedExtendedData1> dred;
    if (FAILED(device.QueryInterface(IID_PPV_ARGS(&dred))))
    {
        lines.emplace_back("no removal data on this system");
        return lines;
    }
    DescribeBreadcrumbs(*dred.Get(), lines);
    DescribePageFault(*dred.Get(), lines);
    return lines;
}
} // namespace OpenEra::Graphics
