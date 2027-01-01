#pragma once

#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace ammod::audio {

// Includes the terminator. Never truncate an opaque MMDevice ID to fit IPC.
inline constexpr std::size_t kOutputDeviceIdChars = 128;

constexpr bool CanSaveEndpointId(std::wstring_view id) noexcept {
    // The installed INI is ASCII. Keep profile quoting and line breaks out
    // of the value. Empty means follow the original Apple Music route.
    return id.size() < kOutputDeviceIdChars &&
        std::all_of(id.begin(), id.end(), [](wchar_t c) {
            return c >= L'!' && c <= L'~' && c != L'"' && c != L'\'';
        });
}

constexpr std::wstring_view OutputEndpoint(std::wstring_view preferred,
                                           std::wstring_view native) noexcept {
    return preferred.empty() ? native : preferred;
}

struct OutputDevice {
    std::wstring id;
    std::wstring name;
};

// Index zero is automatic. An offline preference gets its own final row
// instead of looking like the user selected automatic routing.
inline std::size_t SelectedOutputIndex(const std::vector<OutputDevice>& devices,
                                       std::wstring_view preferred) noexcept {
    if (preferred.empty()) return 0;
    const auto it = std::find_if(devices.begin(), devices.end(),
        [&](const OutputDevice& device) { return device.id == preferred; });
    return 1 + static_cast<std::size_t>(it - devices.begin());
}

} // namespace ammod::audio
