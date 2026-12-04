#pragma once

#include <string>
#include <string_view>
#include <vector>

#include <d3d12.h>

namespace OpenEra::Graphics
{
// What the desktop device can tell about a title's GPU work, for working out what it did wrong. Both cost time,
// so both are off unless set in the environment:
// - OPENERA_DRED (any value): D3D12's removal data, the breadcrumbs of each list's commands and the page fault.
// - OPENERA_D3D_DEBUG: the debug layer, whose messages are logged; "gpu" adds GPU-based validation.

// Turns on what's asked for. Call before creating the device.
void EnableDiagnostics() noexcept;
// Whether the removal data is asked for, so work can be marked for its breadcrumbs.
[[nodiscard]] bool RemovalDataEnabled() noexcept;
// While the removal data is on: each list's draws and dispatches, in order, as the shaders they ran, so a hung
// one is named. Forgotten when the list is reset.
void NoteWork(const void* list, std::wstring_view shaders) noexcept;
void ForgetWork(const void* list) noexcept;
// Logs the debug layer's messages from `device`, if it's on.
void WatchMessages(ID3D12Device& device) noexcept;

// The removal reason and, if the removal data is on, the lists that didn't finish (the command each stopped at
// and those around it) and the faulting address. Empty if the device isn't removed.
std::vector<std::string> DescribeRemoval(ID3D12Device& device);
} // namespace OpenEra::Graphics
