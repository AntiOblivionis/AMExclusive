#pragma once

#include <windows.h>
#include <audioclient.h>

namespace ammod::audio {

// Stable, project-owned HRESULTs used across the audio core, Agent IPC and UI.
inline constexpr HRESULT kUnsupportedLocalInt32 =
    MAKE_HRESULT(SEVERITY_ERROR, FACILITY_ITF, 0x201);
inline constexpr HRESULT kBitPerfectFormatUnavailable =
    MAKE_HRESULT(SEVERITY_ERROR, FACILITY_ITF, 0x202);
inline constexpr HRESULT kExclusiveFormatUnavailable =
    MAKE_HRESULT(SEVERITY_ERROR, FACILITY_ITF, 0x203);
inline constexpr HRESULT kEndpointDrainTimeout =
    MAKE_HRESULT(SEVERITY_ERROR, FACILITY_ITF, 0x204);

constexpr bool IsHardwareBufferRejection(HRESULT error) noexcept {
    return error == AUDCLNT_E_BUFFER_SIZE_NOT_ALIGNED ||
           error == AUDCLNT_E_BUFFER_SIZE_ERROR ||
           error == AUDCLNT_E_INVALID_DEVICE_PERIOD ||
           error == AUDCLNT_E_BUFDURATION_PERIOD_NOT_EQUAL;
}

constexpr bool IsPlaybackRejection(HRESULT error) noexcept {
    return error == kUnsupportedLocalInt32 || error == kBitPerfectFormatUnavailable ||
           error == kExclusiveFormatUnavailable || IsHardwareBufferRejection(error);
}

} // namespace ammod::audio
