#pragma once

#include <windows.h>
#include <mmdeviceapi.h>
#include <wrl.h>
#include <functiondiscoverykeys_devpkey.h>

#include <atomic>
#include <optional>
#include <string>
#include <vector>

namespace ammod::audio {

struct OutputDevice {
    std::wstring id;
    std::wstring name;
    bool operator==(const OutputDevice&) const = default;
};

inline std::optional<std::vector<OutputDevice>> EnumerateOutputs(IMMDeviceEnumerator* enumerator) {
    ::Microsoft::WRL::ComPtr<IMMDeviceCollection> devices;
    UINT count{};
    if (!enumerator || FAILED(enumerator->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &devices)) ||
        FAILED(devices->GetCount(&count))) return std::nullopt;
    std::vector<OutputDevice> items;
    for (UINT index = 0; index < count; ++index) {
        ::Microsoft::WRL::ComPtr<IMMDevice> device;
        LPWSTR raw{};
        if (FAILED(devices->Item(index, &device)) || FAILED(device->GetId(&raw))) continue;
        std::wstring id(raw);
        CoTaskMemFree(raw);
        if (id.empty()) continue;
        std::wstring name = id;
        ::Microsoft::WRL::ComPtr<IPropertyStore> properties;
        PROPVARIANT value{};
        if (SUCCEEDED(device->OpenPropertyStore(STGM_READ, &properties)) &&
            SUCCEEDED(properties->GetValue(PKEY_Device_FriendlyName, &value)) &&
            value.vt == VT_LPWSTR && value.pwszVal && *value.pwszVal) name = value.pwszVal;
        PropVariantClear(&value);
        items.push_back({std::move(id), std::move(name)});
    }
    return items;
}

// MMDevice callbacks must not wait, enumerate devices or touch XAML. The
// owning pipe thread coalesces changes and reads a fresh snapshot.
class EndpointChanges final : public Microsoft::WRL::RuntimeClass<
    Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>, IMMNotificationClient> {
public:
    std::atomic<bool> changed{true};

    HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow flow, ERole role, LPCWSTR) override {
        if (flow == eRender && role == eConsole) changed.store(true);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR) override { changed.store(true); return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR) override { changed.store(true); return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR, DWORD) override { changed.store(true); return S_OK; }
    HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY key) override {
        if (IsEqualPropertyKey(key, PKEY_Device_FriendlyName)) changed.store(true);
        return S_OK;
    }
};

class OutputDevices final {
public:
    OutputDevices() {
        changes_ = Microsoft::WRL::Make<EndpointChanges>();
        RefreshEnumerator();
    }
    ~OutputDevices() {
        if (registered_) enumerator_->UnregisterEndpointNotificationCallback(changes_.Get());
    }
    OutputDevices(const OutputDevices&) = delete;
    OutputDevices& operator=(const OutputDevices&) = delete;

    IMMDeviceEnumerator* Enumerator() const noexcept { return enumerator_.Get(); }

    bool Changed() {
        if (registered_) return changes_->changed.exchange(false);
        // The audio service may not have been ready during injection.
        if (GetTickCount64() < retry_) return false;
        RefreshEnumerator();
        return true;
    }

    std::wstring DefaultId() const {
        Microsoft::WRL::ComPtr<IMMDevice> device;
        LPWSTR id{};
        if (!enumerator_ || FAILED(enumerator_->GetDefaultAudioEndpoint(eRender, eConsole, &device)) ||
            FAILED(device->GetId(&id))) return {};
        std::wstring result(id);
        CoTaskMemFree(id);
        return result;
    }

private:
    void RefreshEnumerator() {
        retry_ = GetTickCount64() + 2000;
        enumerator_.Reset();
        if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_INPROC_SERVER,
                                       IID_PPV_ARGS(&enumerator_))) && changes_) {
            registered_ = SUCCEEDED(enumerator_->RegisterEndpointNotificationCallback(changes_.Get()));
        }
    }
    Microsoft::WRL::ComPtr<IMMDeviceEnumerator> enumerator_;
    Microsoft::WRL::ComPtr<EndpointChanges> changes_;
    bool registered_{};
    ULONGLONG retry_{};
};

} // namespace ammod::audio
