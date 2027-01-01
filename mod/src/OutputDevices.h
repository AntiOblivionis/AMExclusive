#pragma once

#include <windows.h>
#include <mmdeviceapi.h>
#include <wrl.h>
#include <functiondiscoverykeys_devpkey.h>

#include <atomic>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace ammod::audio {

struct OutputDevice {
    std::wstring id;
    std::wstring name;
    bool operator==(const OutputDevice&) const = default;
};

// MMDevice callbacks must not wait, enumerate devices or touch XAML. The
// owning pipe thread coalesces changes and reads a fresh snapshot.
class EndpointChanges final : public Microsoft::WRL::RuntimeClass<
    Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>, IMMNotificationClient> {
public:
    std::atomic<bool> changed{};

    HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow, ERole, LPCWSTR) override { return S_OK; }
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
    OutputDevices() = default;
    ~OutputDevices() { Disconnect(); }
    OutputDevices(const OutputDevices&) = delete;
    OutputDevices& operator=(const OutputDevices&) = delete;

    IMMDeviceEnumerator* Enumerator() const noexcept { return enumerator_.Get(); }

    std::optional<std::vector<OutputDevice>> Poll() {
        const auto now = GetTickCount64();
        const bool notified = registered_ && changes_->changed.exchange(false);
        if (!notified && now < retry_) return std::nullopt;
        // A notification can arrive before the audio service or a new
        // endpoint is ready. Retry incomplete reads without another event.
        retry_ = now + 2000;
        if (!registered_) {
            enumerator_.Reset();
            if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_INPROC_SERVER,
                                        IID_PPV_ARGS(&enumerator_)))) return std::nullopt;
            registered_ = changes_ && SUCCEEDED(enumerator_->RegisterEndpointNotificationCallback(changes_.Get()));
        }
        Microsoft::WRL::ComPtr<IMMDeviceCollection> devices;
        UINT count{};
        if (FAILED(enumerator_->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &devices)) ||
            !devices || FAILED(devices->GetCount(&count))) {
            Disconnect();
            return std::nullopt;
        }
        std::vector<OutputDevice> items;
        bool missingName = false;
        for (UINT index = 0; index < count; ++index) {
            Microsoft::WRL::ComPtr<IMMDevice> device;
            LPWSTR raw{};
            if (FAILED(devices->Item(index, &device)) || !device ||
                FAILED(device->GetId(&raw)) || !raw) continue;
            std::wstring id(raw);
            CoTaskMemFree(raw);
            if (id.empty()) continue;
            std::wstring name = id;
            Microsoft::WRL::ComPtr<IPropertyStore> properties;
            PROPVARIANT value{};
            if (SUCCEEDED(device->OpenPropertyStore(STGM_READ, &properties)) && properties &&
                SUCCEEDED(properties->GetValue(PKEY_Device_FriendlyName, &value)) &&
                value.vt == VT_LPWSTR && value.pwszVal && *value.pwszVal) name = value.pwszVal;
            else missingName = true;
            PropVariantClear(&value);
            items.push_back({std::move(id), std::move(name)});
        }
        // A complete snapshot can still predate the change that triggered it.
        // Recheck once after a notification or a missing name, then stay idle
        // even for endpoints that never expose a friendly name.
        if (registered_ && items.size() == count) {
            if (!notified && (!missingName || retriedName_)) retry_ = MAXULONGLONG;
            retriedName_ = missingName;
        }
        return items;
    }

private:
    void Disconnect() {
        if (registered_) enumerator_->UnregisterEndpointNotificationCallback(changes_.Get());
        registered_ = false;
        enumerator_.Reset();
    }
    Microsoft::WRL::ComPtr<IMMDeviceEnumerator> enumerator_;
    Microsoft::WRL::ComPtr<EndpointChanges> changes_ = Microsoft::WRL::Make<EndpointChanges>();
    bool registered_{};
    bool retriedName_{};
    ULONGLONG retry_{};
};

} // namespace ammod::audio
