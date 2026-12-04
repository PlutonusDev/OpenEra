#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <span>
#include <vector>

#include <d3d12.h>
#include <wrl/client.h>

namespace OpenEra::Graphics
{
// Unified memory as recompiled shaders see it: they read and write title GPU addresses, as native code does.
// Each backing buffer is cut into windows, each with a raw UAV in a table of views; a page table in a buffer
// maps every 64 KiB title page to its window. Translated shaders find both through the parameters
// ExtendRootSignature appends to a title's root signature, in register space kShaderMemorySpace:
//   u0..u[kMemoryViews - 1]  the views (a descriptor table)
//   t0                       the page table (a root SRV)
//   b0                       two root constants: the title address of the draw's user data
class ShaderMemory
{
public:
    static constexpr uint32_t kSpace = 100;
    static constexpr uint32_t kViews = 2048;
    static constexpr unsigned kPageBits = 16;
    static constexpr unsigned kWindowBits = 28; // A raw view addresses at most 256 MiB.
    // The page table: kRootEntries words of leaf numbers (1-based, by address bits 32-46), then kLeaves leaves
    // of kLeafEntries words, one per page: view << 12 | the page within the view's window. View 0 is null, so
    // translated shaders look pages up without branches: unmapped ones read zeros and drop writes.
    static constexpr uint32_t kRootEntries = 1U << 15;
    static constexpr uint32_t kLeafEntries = 1U << 16;
    static constexpr uint32_t kLeaves = 64;
    static constexpr uint64_t kTableBytes = (uint64_t{kRootEntries} + (uint64_t{kLeaves} * kLeafEntries)) * 4;

    ShaderMemory() = default;
    ~ShaderMemory();
    ShaderMemory(const ShaderMemory&) = delete;
    ShaderMemory& operator=(const ShaderMemory&) = delete;
    ShaderMemory(ShaderMemory&&) = delete;
    ShaderMemory& operator=(ShaderMemory&&) = delete;

    // Makes the page table on `device`; false if it can't be. Once only: later calls answer whether it's there.
    bool Attach(ID3D12Device& device) noexcept;
    [[nodiscard]] bool Attached() const noexcept;

    // [title, title + size) is `buffer` from `offset` on. Whole pages; false if it can't all be mapped.
    bool Map(uint64_t title, uint64_t size, ID3D12Resource& buffer, uint64_t offset) noexcept;
    void Unmap(uint64_t title, uint64_t size) noexcept;
    // `buffer` is going: its views become null.
    void Forget(const ID3D12Resource& buffer) noexcept;

    // A table of kViews descriptors in a CBV/SRV/UAV heap that views are written to, now and as they're made.
    void AddViewTable(D3D12_CPU_DESCRIPTOR_HANDLE start) noexcept;
    void RemoveViewTable(D3D12_CPU_DESCRIPTOR_HANDLE start) noexcept;

    [[nodiscard]] D3D12_GPU_VIRTUAL_ADDRESS PageTable() const noexcept;

private:
    struct View
    {
        Microsoft::WRL::ComPtr<ID3D12Resource> Buffer;
        uint64_t Window = 0; // Which of the buffer's windows.
    };
    void WriteView(D3D12_CPU_DESCRIPTOR_HANDLE table, uint32_t index) const noexcept;
    std::optional<uint32_t> ViewFor(ID3D12Resource& buffer, uint64_t window);
    std::span<uint32_t> Words() const noexcept;
    uint32_t* Entry(uint64_t title, bool make) noexcept;

    mutable std::mutex m_mutex;
    Microsoft::WRL::ComPtr<ID3D12Device> m_device;
    Microsoft::WRL::ComPtr<ID3D12Resource> m_table;
    uint32_t* m_words = nullptr;
    uint32_t m_leavesUsed = 0;
    uint32_t m_increment = 0;
    std::vector<View> m_views;
    std::map<std::pair<const ID3D12Resource*, uint64_t>, uint32_t> m_viewsByWindow;
    std::vector<D3D12_CPU_DESCRIPTOR_HANDLE> m_tables;
};

// A root signature with ShaderMemory's parameters after the title's, every stage allowed root access; nothing
// if it can't be read or the result is too large. `first` is the views table's parameter index; the page
// table and the user data address follow it.
[[nodiscard]] std::optional<std::vector<std::byte>> ExtendRootSignature(std::span<const std::byte> serialized,
                                                                        uint32_t& first);
} // namespace OpenEra::Graphics
