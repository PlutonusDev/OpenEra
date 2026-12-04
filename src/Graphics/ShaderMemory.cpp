#include "ShaderMemory.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <iterator>

namespace OpenEra::Graphics
{
namespace
{
using Microsoft::WRL::ComPtr;

constexpr uint64_t kPage = uint64_t{1} << ShaderMemory::kPageBits;
constexpr uint64_t kWindow = uint64_t{1} << ShaderMemory::kWindowBits;
constexpr unsigned kViewShift = ShaderMemory::kWindowBits - ShaderMemory::kPageBits;

constexpr D3D12_UNORDERED_ACCESS_VIEW_DESC RawView(uint64_t first, uint32_t count) noexcept
{
    D3D12_UNORDERED_ACCESS_VIEW_DESC desc{};
    desc.Format = DXGI_FORMAT_R32_TYPELESS;
    desc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    desc.Buffer = {.FirstElement = first,
                   .NumElements = count,
                   .StructureByteStride = 0,
                   .CounterOffsetInBytes = 0,
                   .Flags = D3D12_BUFFER_UAV_FLAG_RAW};
    return desc;
}

[[gsl::suppress("f.6")]] ComPtr<ID3D12Resource> MakeTable(ID3D12Device& device, D3D12_HEAP_PROPERTIES heap) noexcept
{
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = ShaderMemory::kTableBytes;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> table;
    if (FAILED(device.CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_GENERIC_READ,
                                              nullptr, IID_PPV_ARGS(&table))))
    {
        return nullptr;
    }
    return table;
}
} // namespace

[[gsl::suppress("f.6")]] ShaderMemory::~ShaderMemory()
{
    if (m_table != nullptr && m_words != nullptr)
    {
        m_table->Unmap(0, nullptr);
    }
}

[[gsl::suppress("f.6")]] bool ShaderMemory::Attach(ID3D12Device& device) noexcept
{
    const std::scoped_lock lock(m_mutex);
    if (m_device != nullptr)
    {
        return m_table != nullptr;
    }
    m_device = &device;
    m_increment = device.GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    // CPU-cached memory the GPU reads, as unified memory's system pool; else an upload heap.
    m_table = MakeTable(device, D3D12_HEAP_PROPERTIES{.Type = D3D12_HEAP_TYPE_CUSTOM,
                                                      .CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_WRITE_BACK,
                                                      .MemoryPoolPreference = D3D12_MEMORY_POOL_L0,
                                                      .CreationNodeMask = 0,
                                                      .VisibleNodeMask = 0});
    if (m_table == nullptr)
    {
        m_table = MakeTable(device, D3D12_HEAP_PROPERTIES{.Type = D3D12_HEAP_TYPE_UPLOAD,
                                                          .CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                                                          .MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN,
                                                          .CreationNodeMask = 0,
                                                          .VisibleNodeMask = 0});
    }
    void* mapped = nullptr;
    if (m_table == nullptr || FAILED(m_table->Map(0, nullptr, &mapped)))
    {
        m_table = nullptr;
        return false;
    }
    m_words = static_cast<uint32_t*>(mapped);
    std::memset(m_words, 0, kTableBytes);
    return true;
}

bool ShaderMemory::Attached() const noexcept
{
    const std::scoped_lock lock(m_mutex);
    return m_words != nullptr;
}

[[gsl::suppress("f.6")]] D3D12_GPU_VIRTUAL_ADDRESS ShaderMemory::PageTable() const noexcept
{
    const std::scoped_lock lock(m_mutex);
    return m_table != nullptr ? m_table->GetGPUVirtualAddress() : 0;
}

[[gsl::suppress("bounds.1"), gsl::suppress("type.1")]] std::span<uint32_t> ShaderMemory::Words() const noexcept
{
    return {m_words, static_cast<size_t>(kTableBytes / 4)};
}

// The page's word, its leaf made if `make`; null outside the table or with no leaf left.
[[gsl::suppress("bounds.4")]] uint32_t* ShaderMemory::Entry(uint64_t title, bool make) noexcept
{
    const uint64_t root = title >> 32;
    if (m_words == nullptr || root >= kRootEntries)
    {
        return nullptr;
    }
    const auto words = Words();
    uint32_t& leaf = words[root]; // NOLINT(cppcoreguidelines-pro-bounds-avoid-unchecked-container-access)
    if (leaf == 0)
    {
        if (!make || m_leavesUsed == kLeaves)
        {
            return nullptr;
        }
        leaf = ++m_leavesUsed;
    }
    // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-avoid-unchecked-container-access): within the table.
    return &words[kRootEntries + (static_cast<size_t>(leaf - 1) * kLeafEntries) +
                  ((title >> kPageBits) & (kLeafEntries - 1))];
}

[[gsl::suppress("f.6"), gsl::suppress("type.1"), gsl::suppress("type.4")]] void ShaderMemory::WriteView(
    D3D12_CPU_DESCRIPTOR_HANDLE table, uint32_t index) const noexcept
{
    const D3D12_CPU_DESCRIPTOR_HANDLE handle{table.ptr + (size_t{index} * m_increment)};
    if (index >= m_views.size() || m_views.at(index).Buffer == nullptr)
    {
        const auto desc = RawView(0, 1);
        m_device->CreateUnorderedAccessView(nullptr, nullptr, &desc, handle);
        return;
    }
    const View& view = m_views.at(index);
    const uint64_t start = view.Window * kWindow;
    const uint64_t bytes = std::min(kWindow, view.Buffer->GetDesc().Width - start);
    const auto desc = RawView(start / 4, static_cast<uint32_t>(bytes / 4));
    m_device->CreateUnorderedAccessView(view.Buffer.Get(), nullptr, &desc, handle);
}

[[gsl::suppress("type.1")]] std::optional<uint32_t> ShaderMemory::ViewFor(ID3D12Resource& buffer, uint64_t window)
{
    if (const auto found = m_viewsByWindow.find({&buffer, window}); found != m_viewsByWindow.end())
    {
        return found->second;
    }
    if (m_views.empty())
    {
        m_views.emplace_back(); // View 0 stays null: unmapped pages read zeros through it.
    }
    auto free = std::find_if(std::next(m_views.begin()), m_views.end(),
                             [](const View& view) noexcept { return view.Buffer == nullptr; });
    if (free == m_views.end())
    {
        if (m_views.size() == kViews)
        {
            return std::nullopt;
        }
        m_views.emplace_back();
        free = std::prev(m_views.end());
    }
    free->Buffer = &buffer;
    free->Window = window;
    const auto index = static_cast<uint32_t>(free - m_views.begin());
    m_viewsByWindow.emplace(std::pair{&buffer, window}, index);
    for (const auto table : m_tables)
    {
        WriteView(table, index);
    }
    return index;
}

[[gsl::suppress("type.1")]] bool ShaderMemory::Map(uint64_t title, uint64_t size, ID3D12Resource& buffer,
                                                   uint64_t offset) noexcept
{
    try
    {
        const std::scoped_lock lock(m_mutex);
        if (m_words == nullptr || title % kPage != 0 || offset % kPage != 0)
        {
            return false;
        }
        for (uint64_t done = 0; done < size; done += kPage)
        {
            const uint64_t at = offset + done;
            const auto view = ViewFor(buffer, at / kWindow);
            uint32_t* const entry = view ? Entry(title + done, true) : nullptr;
            if (entry == nullptr)
            {
                return false;
            }
            *entry = (*view << kViewShift) | static_cast<uint32_t>((at % kWindow) >> kPageBits);
        }
        return true;
    }
    catch (...)
    {
        return false;
    }
}

void ShaderMemory::Unmap(uint64_t title, uint64_t size) noexcept
{
    const std::scoped_lock lock(m_mutex);
    for (uint64_t done = 0; done < size; done += kPage)
    {
        if (uint32_t* const entry = Entry(title + done, false); entry != nullptr)
        {
            *entry = 0;
        }
    }
}

void ShaderMemory::Forget(const ID3D12Resource& buffer) noexcept
{
    const std::scoped_lock lock(m_mutex);
    for (auto found = m_viewsByWindow.begin(); found != m_viewsByWindow.end();)
    {
        if (found->first.first != &buffer)
        {
            ++found;
            continue;
        }
        m_views.at(found->second) = View{};
        for (const auto table : m_tables)
        {
            WriteView(table, found->second);
        }
        found = m_viewsByWindow.erase(found);
    }
}

void ShaderMemory::AddViewTable(D3D12_CPU_DESCRIPTOR_HANDLE start) noexcept
{
    try
    {
        const std::scoped_lock lock(m_mutex);
        if (m_device == nullptr)
        {
            return;
        }
        m_tables.push_back(start);
        for (uint32_t index = 0; index < kViews; ++index)
        {
            WriteView(start, index);
        }
    }
    catch (...) // NOLINT(bugprone-empty-catch): shaders then read zeros through it.
    {
    }
}

void ShaderMemory::RemoveViewTable(D3D12_CPU_DESCRIPTOR_HANDLE start) noexcept
{
    const std::scoped_lock lock(m_mutex);
    std::erase_if(m_tables, [start](D3D12_CPU_DESCRIPTOR_HANDLE table) noexcept { return table.ptr == start.ptr; });
}

[[gsl::suppress("type.1"), gsl::suppress("bounds.1")]] std::optional<std::vector<std::byte>> ExtendRootSignature(
    std::span<const std::byte> serialized, uint32_t& first)
{
    ComPtr<ID3D12VersionedRootSignatureDeserializer> deserializer;
    const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* title = nullptr;
    if (FAILED(D3D12CreateVersionedRootSignatureDeserializer(serialized.data(), serialized.size(),
                                                             IID_PPV_ARGS(&deserializer))) ||
        FAILED(deserializer->GetRootSignatureDescAtVersion(D3D_ROOT_SIGNATURE_VERSION_1_1, &title)) || title == nullptr)
    {
        return std::nullopt;
    }
    const D3D12_ROOT_SIGNATURE_DESC1& desc = title->Desc_1_1;
    std::vector<D3D12_ROOT_PARAMETER1> parameters;
    if (desc.NumParameters != 0)
    {
        parameters.assign(desc.pParameters, std::next(desc.pParameters, desc.NumParameters));
    }
    first = desc.NumParameters;
    const D3D12_DESCRIPTOR_RANGE1 views{.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV,
                                        .NumDescriptors = ShaderMemory::kViews,
                                        .BaseShaderRegister = 0,
                                        .RegisterSpace = ShaderMemory::kSpace,
                                        .Flags = D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE |
                                                 D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE,
                                        .OffsetInDescriptorsFromTableStart = 0};
    D3D12_ROOT_PARAMETER1 table{};
    table.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    table.DescriptorTable = {.NumDescriptorRanges = 1, .pDescriptorRanges = &views};
    table.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_ROOT_PARAMETER1 pages{};
    pages.ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
    pages.Descriptor = {
        .ShaderRegister = 0, .RegisterSpace = ShaderMemory::kSpace, .Flags = D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE};
    pages.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_ROOT_PARAMETER1 userData{};
    userData.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    userData.Constants = {.ShaderRegister = 0, .RegisterSpace = ShaderMemory::kSpace, .Num32BitValues = 2};
    userData.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    parameters.push_back(table);
    parameters.push_back(pages);
    parameters.push_back(userData);

    constexpr D3D12_ROOT_SIGNATURE_FLAGS kDenied = D3D12_ROOT_SIGNATURE_FLAG_DENY_VERTEX_SHADER_ROOT_ACCESS |
                                                   D3D12_ROOT_SIGNATURE_FLAG_DENY_HULL_SHADER_ROOT_ACCESS |
                                                   D3D12_ROOT_SIGNATURE_FLAG_DENY_DOMAIN_SHADER_ROOT_ACCESS |
                                                   D3D12_ROOT_SIGNATURE_FLAG_DENY_GEOMETRY_SHADER_ROOT_ACCESS |
                                                   D3D12_ROOT_SIGNATURE_FLAG_DENY_PIXEL_SHADER_ROOT_ACCESS |
                                                   D3D12_ROOT_SIGNATURE_FLAG_DENY_AMPLIFICATION_SHADER_ROOT_ACCESS |
                                                   D3D12_ROOT_SIGNATURE_FLAG_DENY_MESH_SHADER_ROOT_ACCESS;
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC extended{}; // NOLINT(bugprone-invalid-enum-default-initialization)
    extended.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    extended.Desc_1_1 = desc;
    extended.Desc_1_1.NumParameters = static_cast<UINT>(parameters.size());
    extended.Desc_1_1.pParameters = parameters.data();
    extended.Desc_1_1.Flags = desc.Flags & ~kDenied;
    ComPtr<ID3DBlob> blob;
    if (FAILED(D3D12SerializeVersionedRootSignature(&extended, &blob, nullptr)) || blob == nullptr)
    {
        return std::nullopt;
    }
    const auto* const bytes = static_cast<const std::byte*>(blob->GetBufferPointer());
    return std::vector<std::byte>(bytes, std::next(bytes, static_cast<ptrdiff_t>(blob->GetBufferSize())));
}
} // namespace OpenEra::Graphics
