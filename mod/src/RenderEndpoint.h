#pragma once

#include "AudioErrors.h"

#include <mmdeviceapi.h>
#include <wrl/client.h>

namespace ammod::audio {

// GetDevice also accepts capture and disabled endpoints. Validate at both
// save and open time, since a USB DAC may disappear between those operations.
inline HRESULT ResolveRenderEndpoint(IMMDeviceEnumerator* enumerator, const wchar_t* id,
                                     IMMDevice** result) noexcept {
    if (!*id) return enumerator->GetDefaultAudioEndpoint(eRender, eConsole, result);

    Microsoft::WRL::ComPtr<IMMDevice> device;
    HRESULT hr = enumerator->GetDevice(id, &device);
    if (hr == E_NOTFOUND) return kOutputDeviceUnavailable;
    if (FAILED(hr)) return hr;
    DWORD state{};
    hr = device->GetState(&state);
    if (FAILED(hr)) return hr;
    if (state != DEVICE_STATE_ACTIVE) return kOutputDeviceUnavailable;
    Microsoft::WRL::ComPtr<IMMEndpoint> endpoint;
    hr = device.As(&endpoint);
    if (FAILED(hr)) return hr;
    EDataFlow flow{};
    hr = endpoint->GetDataFlow(&flow);
    if (FAILED(hr)) return hr;
    if (flow != eRender) return kOutputDeviceUnavailable;
    *result = device.Detach();
    return S_OK;
}

} // namespace ammod::audio
