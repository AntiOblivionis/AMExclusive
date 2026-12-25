#include "NativeRenderGateProxy.h"

#include <algorithm>
#include <avrt.h>
#include <ksmedia.h>
#include <new>

namespace ammod::audio_v2 {

namespace {

constexpr REFERENCE_TIME kReferenceTimePerSecond = 10000000;

// Apple never needs to observe the physical endpoint's Windows shared-mode
// contract.  AME presents one stable software terminal to Apple's scheduler;
// the real device is opened separately by ACv2 in source-native exclusive mode.
constexpr UINT32 kDefaultSoftwareSampleRate = 384000u;
constexpr WORD kDefaultSoftwareChannels = 2u;
constexpr WORD kDefaultSoftwareBitsPerSample = 32u;
constexpr WORD kDefaultSoftwareBlockAlign = 8u;
constexpr REFERENCE_TIME kSoftwareEnginePeriod = 100000; // 10 ms
constexpr REFERENCE_TIME kSoftwareBufferDuration = 220000; // 22 ms

UINT32 FramesForDuration(UINT32 sampleRate, REFERENCE_TIME duration) noexcept {
    if (sampleRate == 0 || duration <= 0) return 0;
    const auto frames =
        (static_cast<std::uint64_t>(sampleRate) * static_cast<std::uint64_t>(duration) +
         static_cast<std::uint64_t>(kReferenceTimePerSecond) - 1u) /
        static_cast<std::uint64_t>(kReferenceTimePerSecond);
    return static_cast<UINT32>(std::max<std::uint64_t>(1u, frames));
}

UINT32 SoftwareQuantumFrames(UINT32 sampleRate) noexcept {
    return FramesForDuration(sampleRate, kSoftwareEnginePeriod);
}

UINT32 SoftwareBufferFrames(UINT32 sampleRate) noexcept {
    return FramesForDuration(sampleRate, kSoftwareBufferDuration);
}

WAVEFORMATEXTENSIBLE DefaultSoftwareMixFormat(UINT32 sampleRate = kDefaultSoftwareSampleRate) noexcept {
    WAVEFORMATEXTENSIBLE format{};
    format.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
    format.Format.nChannels = kDefaultSoftwareChannels;
    format.Format.nSamplesPerSec = sampleRate;
    format.Format.wBitsPerSample = kDefaultSoftwareBitsPerSample;
    format.Format.nBlockAlign = kDefaultSoftwareBlockAlign;
    format.Format.nAvgBytesPerSec = sampleRate * kDefaultSoftwareBlockAlign;
    format.Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
    format.Samples.wValidBitsPerSample = kDefaultSoftwareBitsPerSample;
    format.dwChannelMask = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT;
    format.SubFormat = KSDATAFORMAT_SUBTYPE_IEEE_FLOAT;
    return format;
}

HRESULT AllocateSoftwareMixFormat(WAVEFORMATEX** format,
                                  UINT32 sampleRate = kDefaultSoftwareSampleRate) noexcept {
    if (!format) return E_POINTER;
    *format = nullptr;
    auto* allocated = static_cast<WAVEFORMATEXTENSIBLE*>(
        CoTaskMemAlloc(sizeof(WAVEFORMATEXTENSIBLE)));
    if (!allocated) return E_OUTOFMEMORY;
    *allocated = DefaultSoftwareMixFormat(sampleRate);
    *format = &allocated->Format;
    return S_OK;
}

bool IsUsableSharedFormat(const WAVEFORMATEX* format) noexcept {
    return format && format->nSamplesPerSec != 0 && format->nChannels != 0 &&
        format->nBlockAlign != 0;
}

class PumpAudioClock final : public IAudioClock {
public:
    explicit PumpAudioClock(std::shared_ptr<SoftwareRenderBuffer> buffer) noexcept
        : buffer_(std::move(buffer)) {
        QueryPerformanceFrequency(&frequency_);
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** object) override {
        if (ammod::ProcessExiting()) return AUDCLNT_E_SERVICE_NOT_RUNNING;
        if (!object) return E_POINTER;
        *object = nullptr;
        if (iid == __uuidof(IUnknown) || iid == __uuidof(IAudioClock)) {
            *object = static_cast<IAudioClock*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override { return ++references_; }

    ULONG STDMETHODCALLTYPE Release() override {
        if (ammod::ProcessExiting()) return 1;
        const ULONG remaining = --references_;
        if (!remaining) delete this;
        return remaining;
    }

    HRESULT STDMETHODCALLTYPE GetFrequency(UINT64* frequency) override {
        if (ammod::ProcessExiting()) return AUDCLNT_E_SERVICE_NOT_RUNNING;
        if (!frequency) return E_POINTER;
        *frequency = buffer_->Rate();
        return *frequency != 0 ? S_OK : AUDCLNT_E_NOT_INITIALIZED;
    }

    HRESULT STDMETHODCALLTYPE GetPosition(UINT64* position, UINT64* qpcPosition) override {
        if (ammod::ProcessExiting()) return AUDCLNT_E_SERVICE_NOT_RUNNING;
        if (!position) return E_POINTER;
        *position = buffer_->Position();
        if (!qpcPosition) return S_OK;
        LARGE_INTEGER now{};
        if (!QueryPerformanceCounter(&now) || frequency_.QuadPart <= 0) {
            *qpcPosition = 0;
            return E_FAIL;
        }
        const auto ticks = static_cast<UINT64>(now.QuadPart);
        const auto frequency = static_cast<UINT64>(frequency_.QuadPart);
        *qpcPosition = (ticks / frequency) * 10000000ULL +
            ((ticks % frequency) * 10000000ULL) / frequency;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetCharacteristics(DWORD* characteristics) override {
        if (ammod::ProcessExiting()) return AUDCLNT_E_SERVICE_NOT_RUNNING;
        if (!characteristics) return E_POINTER;
        // The SDK used by the Apple Music package does not expose a named
        // fixed-clock characteristic; zero is the documented neutral value
        // and the graph only consumes the position/frequency pair here.
        *characteristics = 0;
        return S_OK;
    }

private:
    ~PumpAudioClock() = default;

    std::shared_ptr<SoftwareRenderBuffer> buffer_;
    LARGE_INTEGER frequency_{};
    std::atomic<ULONG> references_{1};
};

class PumpStreamVolume final : public IAudioStreamVolume {
public:
    PumpStreamVolume() noexcept { volumes_.fill(1.0f); }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** object) override {
        if (ammod::ProcessExiting()) return AUDCLNT_E_SERVICE_NOT_RUNNING;
        if (!object) return E_POINTER;
        *object = nullptr;
        if (iid == __uuidof(IUnknown) || iid == __uuidof(IAudioStreamVolume)) {
            *object = static_cast<IAudioStreamVolume*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override { return ++references_; }

    ULONG STDMETHODCALLTYPE Release() override {
        if (ammod::ProcessExiting()) return 1;
        const ULONG remaining = --references_;
        if (!remaining) delete this;
        return remaining;
    }

    HRESULT STDMETHODCALLTYPE GetChannelCount(UINT32* channelCount) override {
        if (ammod::ProcessExiting()) return AUDCLNT_E_SERVICE_NOT_RUNNING;
        if (!channelCount) return E_POINTER;
        *channelCount = 2;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE SetChannelVolume(UINT32 channel, const float volume) override {
        if (ammod::ProcessExiting()) return AUDCLNT_E_SERVICE_NOT_RUNNING;
        if (channel >= volumes_.size() || volume < 0.0f || volume > 1.0f) return E_INVALIDARG;
        std::lock_guard lock(mutex_);
        volumes_[channel] = volume;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetChannelVolume(UINT32 channel, float* volume) override {
        if (ammod::ProcessExiting()) return AUDCLNT_E_SERVICE_NOT_RUNNING;
        if (!volume) return E_POINTER;
        if (channel >= volumes_.size()) return E_INVALIDARG;
        std::lock_guard lock(mutex_);
        *volume = volumes_[channel];
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE SetAllVolumes(UINT32 channelCount,
                                             const float* volumes) override {
        if (ammod::ProcessExiting()) return AUDCLNT_E_SERVICE_NOT_RUNNING;
        if (!volumes) return E_POINTER;
        if (channelCount != volumes_.size()) return E_INVALIDARG;
        for (UINT32 index = 0; index < channelCount; ++index) {
            if (volumes[index] < 0.0f || volumes[index] > 1.0f) return E_INVALIDARG;
        }
        std::lock_guard lock(mutex_);
        std::copy_n(volumes, volumes_.size(), volumes_.begin());
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetAllVolumes(UINT32 channelCount, float* volumes) override {
        if (ammod::ProcessExiting()) return AUDCLNT_E_SERVICE_NOT_RUNNING;
        if (!volumes) return E_POINTER;
        if (channelCount != volumes_.size()) return E_INVALIDARG;
        std::lock_guard lock(mutex_);
        std::copy_n(volumes_.begin(), volumes_.size(), volumes);
        return S_OK;
    }

private:
    ~PumpStreamVolume() = default;

    std::mutex mutex_;
    std::array<float, 2> volumes_{};
    std::atomic<ULONG> references_{1};
};

class PumpSessionControl final : public IAudioSessionControl2 {
public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** object) override {
        if (ammod::ProcessExiting()) return AUDCLNT_E_SERVICE_NOT_RUNNING;
        if (!object) return E_POINTER;
        *object = nullptr;
        if (iid == __uuidof(IUnknown) || iid == __uuidof(IAudioSessionControl2)) {
            *object = static_cast<IAudioSessionControl2*>(this);
            AddRef();
            return S_OK;
        }
        if (iid == __uuidof(IAudioSessionControl)) {
            *object = static_cast<IAudioSessionControl*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override { return ++references_; }

    ULONG STDMETHODCALLTYPE Release() override {
        if (ammod::ProcessExiting()) return 1;
        const ULONG remaining = --references_;
        if (!remaining) delete this;
        return remaining;
    }

    HRESULT STDMETHODCALLTYPE GetState(AudioSessionState* state) override {
        if (ammod::ProcessExiting()) return AUDCLNT_E_SERVICE_NOT_RUNNING;
        if (!state) return E_POINTER;
        *state = AudioSessionStateActive;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetDisplayName(LPWSTR* name) override {
        if (ammod::ProcessExiting()) return AUDCLNT_E_SERVICE_NOT_RUNNING;
        return CopyString(name, L"Apple Music");
    }

    HRESULT STDMETHODCALLTYPE SetDisplayName(LPCWSTR, LPCGUID) override {
        if (ammod::ProcessExiting()) return AUDCLNT_E_SERVICE_NOT_RUNNING; return S_OK; }

    HRESULT STDMETHODCALLTYPE GetIconPath(LPWSTR* path) override {
        if (ammod::ProcessExiting()) return AUDCLNT_E_SERVICE_NOT_RUNNING;
        return CopyString(path, L"");
    }

    HRESULT STDMETHODCALLTYPE SetIconPath(LPCWSTR, LPCGUID) override {
        if (ammod::ProcessExiting()) return AUDCLNT_E_SERVICE_NOT_RUNNING; return S_OK; }

    HRESULT STDMETHODCALLTYPE GetGroupingParam(GUID* grouping) override {
        if (ammod::ProcessExiting()) return AUDCLNT_E_SERVICE_NOT_RUNNING;
        if (!grouping) return E_POINTER;
        *grouping = GUID_NULL;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE SetGroupingParam(LPCGUID, LPCGUID) override {
        if (ammod::ProcessExiting()) return AUDCLNT_E_SERVICE_NOT_RUNNING; return S_OK; }

    HRESULT STDMETHODCALLTYPE RegisterAudioSessionNotification(
        IAudioSessionEvents*) override {
        if (ammod::ProcessExiting()) return AUDCLNT_E_SERVICE_NOT_RUNNING; return S_OK; }

    HRESULT STDMETHODCALLTYPE UnregisterAudioSessionNotification(
        IAudioSessionEvents*) override {
        if (ammod::ProcessExiting()) return AUDCLNT_E_SERVICE_NOT_RUNNING; return S_OK; }

    HRESULT STDMETHODCALLTYPE GetSessionIdentifier(LPWSTR* identifier) override {
        if (ammod::ProcessExiting()) return AUDCLNT_E_SERVICE_NOT_RUNNING;
        return CopyString(identifier, L"AMExclusive/pump-session");
    }

    HRESULT STDMETHODCALLTYPE GetSessionInstanceIdentifier(LPWSTR* identifier) override {
        if (ammod::ProcessExiting()) return AUDCLNT_E_SERVICE_NOT_RUNNING;
        return CopyString(identifier, L"AMExclusive/pump-session-instance");
    }

    HRESULT STDMETHODCALLTYPE GetProcessId(DWORD* processId) override {
        if (ammod::ProcessExiting()) return AUDCLNT_E_SERVICE_NOT_RUNNING;
        if (!processId) return E_POINTER;
        *processId = GetCurrentProcessId();
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE IsSystemSoundsSession() override {
        if (ammod::ProcessExiting()) return AUDCLNT_E_SERVICE_NOT_RUNNING; return S_FALSE; }

    HRESULT STDMETHODCALLTYPE SetDuckingPreference(BOOL) override {
        if (ammod::ProcessExiting()) return AUDCLNT_E_SERVICE_NOT_RUNNING; return S_OK; }

private:
    static HRESULT CopyString(LPWSTR* destination, LPCWSTR value) noexcept {
        if (!destination) return E_POINTER;
        *destination = nullptr;
        const auto length = value ? wcslen(value) : 0u;
        auto* copy = static_cast<LPWSTR>(CoTaskMemAlloc((length + 1u) * sizeof(wchar_t)));
        if (!copy) return E_OUTOFMEMORY;
        if (length) std::memcpy(copy, value, length * sizeof(wchar_t));
        copy[length] = L'\0';
        *destination = copy;
        return S_OK;
    }

    ~PumpSessionControl() = default;

    std::atomic<ULONG> references_{1};
};

} // namespace

void NativeRenderGateState::Add(NativeRenderGateProxy* proxy) noexcept {
    if (!proxy) return;
    std::lock_guard lock(mutex_);
    proxies_.push_back(proxy);
}

void NativeRenderGateState::Remove(NativeRenderGateProxy* proxy) noexcept {
    if (!proxy) return;
    std::lock_guard lock(mutex_);
    const auto it = std::find(proxies_.begin(), proxies_.end(), proxy);
    if (it != proxies_.end()) proxies_.erase(it);
}

void NativeRenderGateState::DetachAll() noexcept {
    std::lock_guard lock(mutex_);
    for (auto* proxy : proxies_) {
        if (proxy) proxy->DetachInner();
    }
}

void NativeRenderGateState::EnableShadowAll() noexcept {
    std::lock_guard lock(mutex_);
    for (auto* proxy : proxies_) {
        if (proxy) proxy->EnableShadowMode();
    }
}

void NativeRenderGateProxy::DetachInner() noexcept {
    std::unique_lock lock(innerMutex_);
    // Handoff must leave an outstanding software transaction intact.
    if (!inner_) return;
    // The handoff callback can run on a control thread while Apple's render
    // thread is between GetBuffer and ReleaseBuffer. Divert new calls to the
    // private shadow surface, wait for the one real endpoint packet to return,
    // and only then release the inner render service. Releasing it earlier
    // makes the next ReleaseBuffer land on a dead ownership state and can make
    // AMPLibraryAgent fast-fail with STATUS_STACK_BUFFER_OVERRUN.
    handoffPending_ = true;
    drainCv_.wait(lock, [this] { return !nativeBufferInFlight_; });
    // The real packet was returned by its owner before this wait completed.
    // A new shadow packet may already be reserved; it is not an inner packet
    // and must not be released to WASAPI or forgotten during the cutover.
    inner_->Release();
    inner_ = nullptr;
    shadowMode_ = true;
    handoffPending_ = false;
}

void NativeRenderGateProxy::EnableShadowMode() noexcept {
    std::lock_guard lock(innerMutex_);
    shadowMode_ = true;
    handoffPending_ = false;
}

HRESULT STDMETHODCALLTYPE NativeAudioClientProxy::QueryInterface(REFIID iid, void** object) {
        if (ammod::ProcessExiting()) return AUDCLNT_E_SERVICE_NOT_RUNNING;
    if (!object) return E_POINTER;
    *object = nullptr;
    if (iid == __uuidof(IUnknown) || iid == __uuidof(IAudioClient)) {
        *object = static_cast<IAudioClient*>(this);
    } else if (iid == __uuidof(IAudioClient2) && supports2_) {
        *object = static_cast<IAudioClient2*>(this);
    } else if (iid == __uuidof(IAudioClient3) && supports3_) {
        *object = static_cast<IAudioClient3*>(this);
    } else {
        std::lock_guard lock(innerMutex_);
        return inner_ ? inner_->QueryInterface(iid, object) : E_NOINTERFACE;
    }
    AddRef();
    return S_OK;
}

ULONG STDMETHODCALLTYPE NativeAudioClientProxy::Release() {
        if (ammod::ProcessExiting()) return 1;
    const ULONG remaining = --references_;
    if (!remaining) delete this;
    return remaining;
}

HRESULT STDMETHODCALLTYPE NativeAudioClientProxy::Initialize(
    AUDCLNT_SHAREMODE shareMode, DWORD flags, REFERENCE_TIME duration,
    REFERENCE_TIME periodicity, const WAVEFORMATEX* format, LPCGUID sessionGuid) {
        if (ammod::ProcessExiting()) return AUDCLNT_E_SERVICE_NOT_RUNNING;
    HRESULT result = AUDCLNT_E_NOT_INITIALIZED;
    {
        std::lock_guard control(controlMutex_);
        std::lock_guard lock(innerMutex_);
        if (pumpMode_) {
            result = AUDCLNT_E_ALREADY_INITIALIZED;
        } else if (shareMode == AUDCLNT_SHAREMODE_SHARED) {
            // Shared mode is a pure AME software terminal. The caller's shared
            // engine format is scheduler metadata, not source identity and not
            // the physical Windows endpoint contract. Accept any structurally
            // usable shared format and clock the software pump from that request.
            if (!IsUsableSharedFormat(format)) {
                result = AUDCLNT_E_UNSUPPORTED_FORMAT;
            } else {
                try {
                    softwareBuffer_ = std::make_shared<SoftwareRenderBuffer>(
                        format->nSamplesPerSec, SoftwareBufferFrames(format->nSamplesPerSec));
                } catch (...) {
                    return E_OUTOFMEMORY;
                }
                pumpMode_ = true;
                pumpSampleRate_ = format->nSamplesPerSec;
                pumpQuantumFrames_ = SoftwareQuantumFrames(pumpSampleRate_);
                pumpBufferFrames_ = SoftwareBufferFrames(pumpSampleRate_);
                pumpEventDriven_ = (flags & AUDCLNT_STREAMFLAGS_EVENTCALLBACK) != 0;
                blockAlign_.store(format->nBlockAlign, std::memory_order_release);
                result = S_OK;
            }
        } else if (inner_) {
            result = inner_->Initialize(shareMode, flags, duration, periodicity,
                                        format, sessionGuid);
        }
    }
    if (SUCCEEDED(result) && format) {
        blockAlign_.store(format->nBlockAlign, std::memory_order_release);
    }
    if (callbacks_.onInitialize) {
        callbacks_.onInitialize(callbacks_.context, this, endpoint_.c_str(), shareMode,
                                 flags, format, result);
    }
    return result;
}

HRESULT STDMETHODCALLTYPE NativeAudioClientProxy::GetBufferSize(UINT32* frames) {
        if (ammod::ProcessExiting()) return AUDCLNT_E_SERVICE_NOT_RUNNING;
    HRESULT result = AUDCLNT_E_NOT_INITIALIZED;
    {
        std::lock_guard lock(innerMutex_);
        if (pumpMode_) {
            if (!frames) result = E_POINTER;
            else {
                *frames = pumpBufferFrames_;
                result = pumpBufferFrames_ != 0 ? S_OK : AUDCLNT_E_NOT_INITIALIZED;
            }
        } else if (inner_) {
            result = inner_->GetBufferSize(frames);
        }
    }
    Trace(L"GetBufferSize", result);
    return result;
}

HRESULT STDMETHODCALLTYPE NativeAudioClientProxy::GetStreamLatency(REFERENCE_TIME* latency) {
        if (ammod::ProcessExiting()) return AUDCLNT_E_SERVICE_NOT_RUNNING;
    HRESULT result = AUDCLNT_E_NOT_INITIALIZED;
    {
        std::lock_guard lock(innerMutex_);
        if (pumpMode_) {
            if (!latency) result = E_POINTER;
            else {
                *latency = kSoftwareBufferDuration;
                result = S_OK;
            }
        } else {
            result = inner_ ? inner_->GetStreamLatency(latency) : AUDCLNT_E_NOT_INITIALIZED;
        }
    }
    Trace(L"GetStreamLatency", result);
    return result;
}

HRESULT STDMETHODCALLTYPE NativeAudioClientProxy::GetCurrentPadding(UINT32* frames) {
        if (ammod::ProcessExiting()) return AUDCLNT_E_SERVICE_NOT_RUNNING;
    HRESULT result = AUDCLNT_E_NOT_INITIALIZED;
    {
        std::lock_guard lock(innerMutex_);
        if (pumpMode_) {
            if (!frames) result = E_POINTER;
            else {
                *frames = softwareBuffer_->Padding();
                result = pumpBufferFrames_ != 0 && pumpQuantumFrames_ != 0
                    ? S_OK : AUDCLNT_E_NOT_INITIALIZED;
            }
        } else if (inner_) {
            result = inner_->GetCurrentPadding(frames);
        }
    }
    Trace(L"GetCurrentPadding", result);
    return result;
}

HRESULT STDMETHODCALLTYPE NativeAudioClientProxy::IsFormatSupported(
    AUDCLNT_SHAREMODE mode, const WAVEFORMATEX* format, WAVEFORMATEX** closest) {
        if (ammod::ProcessExiting()) return AUDCLNT_E_SERVICE_NOT_RUNNING;
    HRESULT result = AUDCLNT_E_NOT_INITIALIZED;
    {
        std::lock_guard lock(innerMutex_);
        if (mode == AUDCLNT_SHAREMODE_SHARED) {
            if (!format) {
                result = E_POINTER;
            } else if (IsUsableSharedFormat(format)) {
                if (closest) *closest = nullptr;
                result = S_OK;
            } else {
                result = AUDCLNT_E_UNSUPPORTED_FORMAT;
            }
        } else {
            result = inner_ ? inner_->IsFormatSupported(mode, format, closest)
                            : AUDCLNT_E_NOT_INITIALIZED;
        }
    }
    Trace(L"IsFormatSupported", result);
    return result;
}

HRESULT STDMETHODCALLTYPE NativeAudioClientProxy::GetMixFormat(WAVEFORMATEX** format) {
        if (ammod::ProcessExiting()) return AUDCLNT_E_SERVICE_NOT_RUNNING;
    // This is only AME's advertised software-engine default. It is not source
    // metadata, not a physical Windows endpoint setting, and not an admission
    // requirement for a later shared Initialize call.
    const HRESULT result = AllocateSoftwareMixFormat(format);
    Trace(L"GetMixFormat", result);
    return result;
}

HRESULT STDMETHODCALLTYPE NativeAudioClientProxy::GetDevicePeriod(
    REFERENCE_TIME* defaultPeriod, REFERENCE_TIME* minimumPeriod) {
        if (ammod::ProcessExiting()) return AUDCLNT_E_SERVICE_NOT_RUNNING;
    HRESULT result = S_OK;
    if (!defaultPeriod && !minimumPeriod) {
        result = E_POINTER;
    } else {
        if (defaultPeriod) *defaultPeriod = kSoftwareEnginePeriod;
        if (minimumPeriod) *minimumPeriod = kSoftwareEnginePeriod;
    }
    Trace(L"GetDevicePeriod", result);
    return result;
}

HRESULT STDMETHODCALLTYPE NativeAudioClientProxy::Start() {
        if (ammod::ProcessExiting()) return AUDCLNT_E_SERVICE_NOT_RUNNING;
    HRESULT result = AUDCLNT_E_NOT_INITIALIZED;
    {
        std::lock_guard control(controlMutex_);
        {
            std::lock_guard lock(innerMutex_);
            if (pumpMode_) {
                result = softwareBuffer_->Start();
                pumpStarted_ = SUCCEEDED(result) || pumpStarted_;
            }
            else if (inner_) result = inner_->Start();
        }
        if (SUCCEEDED(result)) {
            result = StartPumpThread();
            if (FAILED(result)) {
                std::lock_guard lock(innerMutex_);
                softwareBuffer_->Stop();
                pumpStarted_ = false;
            }
        }
    }
    if (callbacks_.onStart) callbacks_.onStart(callbacks_.context, this, result);
    return result;
}

HRESULT STDMETHODCALLTYPE NativeAudioClientProxy::Stop() {
        if (ammod::ProcessExiting()) return AUDCLNT_E_SERVICE_NOT_RUNNING;
    // Natural streaming EOF is not guaranteed to produce a final zero-packet
    // Fill before Apple asks the software-backed client to Stop. Give the
    // existing native scheduler a brief chance to finish its producer tail
    // while the pump is still alive. Explicit pause/seek/skip paths are
    // rejected by the runtime callback and return immediately.
    if (callbacks_.beforeStop) {
        (void)callbacks_.beforeStop(callbacks_.context, this);
    }

    HRESULT result = AUDCLNT_E_NOT_INITIALIZED;
    {
        std::lock_guard control(controlMutex_);
        {
            std::lock_guard lock(innerMutex_);
            if (pumpMode_) {
                softwareBuffer_->Stop();
                pumpStarted_ = false;
                result = S_OK;
            }
            else if (inner_) result = inner_->Stop();
        }
        if (pumpMode_) StopPumpThread();
    }
    if (callbacks_.onStop) callbacks_.onStop(callbacks_.context, this, result);
    Trace(L"Stop", result);
    return result;
}

HRESULT STDMETHODCALLTYPE NativeAudioClientProxy::Reset() {
        if (ammod::ProcessExiting()) return AUDCLNT_E_SERVICE_NOT_RUNNING;
    HRESULT result = AUDCLNT_E_NOT_INITIALIZED;
    {
        std::lock_guard control(controlMutex_);
        std::lock_guard lock(innerMutex_);
        if (pumpMode_) {
            result = softwareBuffer_->Reset();
        }
        else if (inner_) result = inner_->Reset();
    }
    if (callbacks_.onReset) callbacks_.onReset(callbacks_.context, this, result);
    Trace(L"Reset", result);
    return result;
}

HRESULT STDMETHODCALLTYPE NativeAudioClientProxy::SetEventHandle(HANDLE eventHandle) {
        if (ammod::ProcessExiting()) return AUDCLNT_E_SERVICE_NOT_RUNNING;
    HRESULT result = AUDCLNT_E_NOT_INITIALIZED;
    {
        std::lock_guard lock(innerMutex_);
        if (pumpMode_) {
            pumpEvent_.store(eventHandle, std::memory_order_release);
            result = eventHandle ? S_OK : E_INVALIDARG;
        } else if (inner_) {
            result = inner_->SetEventHandle(eventHandle);
        }
    }
    Trace(L"SetEventHandle", result);
    return result;
}

HRESULT STDMETHODCALLTYPE NativeAudioClientProxy::GetService(REFIID iid, void** service) {
        if (ammod::ProcessExiting()) return AUDCLNT_E_SERVICE_NOT_RUNNING;
    if (!service) {
        TraceService(iid, E_POINTER);
        return E_POINTER;
    }
    *service = nullptr;
    const wchar_t* serviceName =
        iid == __uuidof(IAudioRenderClient) ? L"GetService[IAudioRenderClient]" :
        iid == __uuidof(IAudioClock) ? L"GetService[IAudioClock]" :
        iid == __uuidof(IAudioStreamVolume) ? L"GetService[IAudioStreamVolume]" :
        iid == __uuidof(IAudioSessionControl) ? L"GetService[IAudioSessionControl]" :
        iid == __uuidof(IAudioSessionControl2) ? L"GetService[IAudioSessionControl2]" :
        L"GetService[other]";
    HRESULT result = AUDCLNT_E_NOT_INITIALIZED;
    bool softwareRender = false;
    bool softwareClock = false;
    bool softwareSession = false;
    {
        std::lock_guard lock(innerMutex_);
        if (pumpMode_ && iid == __uuidof(IAudioRenderClient)) {
            result = S_OK;
            softwareRender = true;
        } else if (pumpMode_ && iid == __uuidof(IAudioClock)) {
            if (!pumpClock_ && pumpSampleRate_ != 0) {
                pumpClock_ = new (std::nothrow) PumpAudioClock(softwareBuffer_);
            }
            if (pumpClock_) {
                pumpClock_->AddRef();
                *service = pumpClock_;
                result = S_OK;
                softwareClock = true;
            } else {
                result = E_OUTOFMEMORY;
            }
        } else if (pumpMode_ && iid == __uuidof(IAudioStreamVolume)) {
            if (!pumpVolume_) pumpVolume_ = new (std::nothrow) PumpStreamVolume();
            if (pumpVolume_) {
                pumpVolume_->AddRef();
                *service = pumpVolume_;
                result = S_OK;
            } else {
                result = E_OUTOFMEMORY;
            }
        } else if (pumpMode_ && (iid == __uuidof(IAudioSessionControl) ||
                                 iid == __uuidof(IAudioSessionControl2))) {
            if (!pumpSession_) pumpSession_ = new (std::nothrow) PumpSessionControl();
            if (pumpSession_) {
                pumpSession_->AddRef();
                *service = iid == __uuidof(IAudioSessionControl2)
                    ? static_cast<IAudioSessionControl2*>(pumpSession_)
                    : static_cast<IAudioSessionControl*>(pumpSession_);
                result = S_OK;
                softwareSession = true;
            } else {
                result = E_OUTOFMEMORY;
            }
        } else if (inner_) {
            result = inner_->GetService(iid, service);
        }
    }
    if (softwareClock) {
        TraceService(iid, S_OK);
        Trace(serviceName, S_OK);
        return S_OK;
    }
    if (softwareSession) {
        TraceService(iid, S_OK);
        Trace(serviceName, S_OK);
        return S_OK;
    }
    if (softwareRender) {
        auto* proxy = new (std::nothrow) NativeRenderGateProxy(
            nullptr, callbacks_, this, blockAlign_.load(std::memory_order_acquire), renderState_, softwareBuffer_);
        if (!proxy) {
            TraceService(iid, E_OUTOFMEMORY);
            Trace(serviceName, E_OUTOFMEMORY);
            return E_OUTOFMEMORY;
        }
        proxy->EnableShadowMode();
        *service = static_cast<IAudioRenderClient*>(proxy);
        TraceService(iid, S_OK);
        Trace(serviceName, S_OK);
        return S_OK;
    }
    if (FAILED(result) || !*service || iid != __uuidof(IAudioRenderClient)) {
        TraceService(iid, result);
        Trace(serviceName, result);
        return result;
    }

    auto* render = static_cast<IAudioRenderClient*>(*service);
    auto* proxy = new (std::nothrow) NativeRenderGateProxy(
        render, callbacks_, this, blockAlign_.load(std::memory_order_acquire), renderState_);
    if (!proxy) {
        render->Release();
        *service = nullptr;
        TraceService(iid, E_OUTOFMEMORY);
        Trace(serviceName, E_OUTOFMEMORY);
        return E_OUTOFMEMORY;
    }
    *service = static_cast<IAudioRenderClient*>(proxy);
    TraceService(iid, S_OK);
    Trace(serviceName, S_OK);
    return S_OK;
}

HRESULT STDMETHODCALLTYPE NativeAudioClientProxy::IsOffloadCapable(
    AUDIO_STREAM_CATEGORY category, BOOL* capable) {
        if (ammod::ProcessExiting()) return AUDCLNT_E_SERVICE_NOT_RUNNING;
    auto* client = Inner2();
    if (!client) return E_NOINTERFACE;
    const HRESULT result = client->IsOffloadCapable(category, capable);
    client->Release();
    return result;
}

HRESULT STDMETHODCALLTYPE NativeAudioClientProxy::SetClientProperties(
    const AudioClientProperties* properties) {
        if (ammod::ProcessExiting()) return AUDCLNT_E_SERVICE_NOT_RUNNING;
    auto* client = Inner2();
    if (!client) return E_NOINTERFACE;
    const HRESULT result = client->SetClientProperties(properties);
    client->Release();
    return result;
}

HRESULT STDMETHODCALLTYPE NativeAudioClientProxy::GetBufferSizeLimits(
    const WAVEFORMATEX* format, BOOL eventDriven, REFERENCE_TIME* minimum,
    REFERENCE_TIME* maximum) {
        if (ammod::ProcessExiting()) return AUDCLNT_E_SERVICE_NOT_RUNNING;
    if (IsUsableSharedFormat(format)) {
        if (!minimum || !maximum) return E_POINTER;
        (void)eventDriven;
        *minimum = kSoftwareEnginePeriod;
        *maximum = kSoftwareBufferDuration;
        return S_OK;
    }
    auto* client = Inner2();
    if (!client) return E_NOINTERFACE;
    const HRESULT result = client->GetBufferSizeLimits(format, eventDriven, minimum, maximum);
    client->Release();
    return result;
}

HRESULT STDMETHODCALLTYPE NativeAudioClientProxy::GetSharedModeEnginePeriod(
    const WAVEFORMATEX* format, UINT32* defaultFrames, UINT32* fundamentalFrames,
    UINT32* minimumFrames, UINT32* maximumFrames) {
        if (ammod::ProcessExiting()) return AUDCLNT_E_SERVICE_NOT_RUNNING;
    if (!format || !defaultFrames || !fundamentalFrames || !minimumFrames || !maximumFrames) {
        return E_POINTER;
    }
    if (!IsUsableSharedFormat(format)) return AUDCLNT_E_UNSUPPORTED_FORMAT;
    const auto quantum = SoftwareQuantumFrames(format->nSamplesPerSec);
    *defaultFrames = quantum;
    *fundamentalFrames = quantum;
    *minimumFrames = quantum;
    *maximumFrames = quantum;
    return S_OK;
}

HRESULT STDMETHODCALLTYPE NativeAudioClientProxy::GetCurrentSharedModeEnginePeriod(
    WAVEFORMATEX** format, UINT32* frames) {
        if (ammod::ProcessExiting()) return AUDCLNT_E_SERVICE_NOT_RUNNING;
    if (!format || !frames) return E_POINTER;
    UINT32 sampleRate{};
    {
        std::lock_guard lock(innerMutex_);
        sampleRate = pumpSampleRate_ ? pumpSampleRate_ : kDefaultSoftwareSampleRate;
    }
    const HRESULT result = AllocateSoftwareMixFormat(format, sampleRate);
    if (FAILED(result)) return result;
    *frames = SoftwareQuantumFrames(sampleRate);
    return S_OK;
}

HRESULT STDMETHODCALLTYPE NativeAudioClientProxy::InitializeSharedAudioStream(
    DWORD flags, UINT32 periodFrames, const WAVEFORMATEX* format, LPCGUID sessionGuid) {
        if (ammod::ProcessExiting()) return AUDCLNT_E_SERVICE_NOT_RUNNING;
    if (!format) return E_POINTER;
    if (!IsUsableSharedFormat(format)) return AUDCLNT_E_UNSUPPORTED_FORMAT;
    if (periodFrames != SoftwareQuantumFrames(format->nSamplesPerSec)) {
        return AUDCLNT_E_INVALID_DEVICE_PERIOD;
    }
    // Route IAudioClient3 shared initialization through the same software-only
    // contract as IAudioClient::Initialize. No physical shared client is touched.
    return Initialize(AUDCLNT_SHAREMODE_SHARED, flags, kSoftwareBufferDuration, 0,
                      format, sessionGuid);
}

IAudioClient2* NativeAudioClientProxy::Inner2() const noexcept {
    std::lock_guard lock(innerMutex_);
    if (!inner_ || !supports2_) return nullptr;
    IAudioClient2* client{};
    return SUCCEEDED(inner_->QueryInterface(
        __uuidof(IAudioClient2), reinterpret_cast<void**>(&client))) ? client : nullptr;
}

void NativeAudioClientProxy::Trace(const wchar_t* method, HRESULT result) noexcept {
    if (callbacks_.onMethod) callbacks_.onMethod(callbacks_.context, this, method, result);
}

void NativeAudioClientProxy::TraceService(REFIID iid, HRESULT result) noexcept {
    if (callbacks_.onService) callbacks_.onService(callbacks_.context, this, iid, result);
}

NativeAudioClientProxy::~NativeAudioClientProxy() {
    if (softwareBuffer_) softwareBuffer_->Stop();
    StopPumpThread();
    IAudioClient* inner{};
    {
        std::lock_guard lock(innerMutex_);
        inner = inner_;
        inner_ = nullptr;
    }
    if (inner) inner->Release();
    if (pumpClock_) {
        pumpClock_->Release();
        pumpClock_ = nullptr;
    }
    if (pumpVolume_) {
        pumpVolume_->Release();
        pumpVolume_ = nullptr;
    }
    if (pumpSession_) {
        pumpSession_->Release();
        pumpSession_ = nullptr;
    }
}

DWORD WINAPI NativeAudioClientProxy::PumpThreadThunk(void* context) noexcept {
    auto* self = static_cast<NativeAudioClientProxy*>(context);
    if (!self) return 0;

    const HANDLE stop = self->pumpStopEvent_;
    if (!stop) return 0;

    DWORD mmcssIndex = 0;
    HANDLE mmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &mmcssIndex);
    if (!mmcss) mmcss = AvSetMmThreadCharacteristicsW(L"Audio", &mmcssIndex);
    if (mmcss) (void)AvSetMmThreadPriority(mmcss, AVRT_PRIORITY_CRITICAL);

    const HANDLE timer = self->pumpTimer_;
    LARGE_INTEGER qpcFreqLi{};
    QueryPerformanceFrequency(&qpcFreqLi);
    const std::int64_t qpcFreq = qpcFreqLi.QuadPart > 0 ? qpcFreqLi.QuadPart : 10'000'000;
    const double nominalQuantumTicks = static_cast<double>(qpcFreq) * 0.010; // exact 10.000 ms

    LARGE_INTEGER nowLi{};
    QueryPerformanceCounter(&nowLi);
    double nextDeadlineQpc = static_cast<double>(nowLi.QuadPart);

    // Gentle crystal-rate tracking against the physical WASAPI exclusive DAC.
    // Bounded to +/-0.2% (+/-20 us per 10ms quantum) so CAWASAPIEngine stays
    // locked to the physical DAC crystal over 1000+ hours with zero watermark
    // rate distortion and zero risk of tripping CoreMedia's +/-100ms filter.
    bool dacTrackActive = false;
    std::uint64_t dacTrackGen = 0;
    double dacBaseHeardSec = 0.0;
    std::uint64_t dacTrackTicks = 0;

    const HANDLE waitHandles[] = {stop, timer};
    for (;;) {
        double quantumTicks = nominalQuantumTicks;
        const bool lowWaterRescue =
            self->callbacks_.pumpPeriodMs &&
            self->callbacks_.pumpPeriodMs(self->callbacks_.context) < 10u;
        if (lowWaterRescue) {
            // Gentle +4% refill (9.600ms quantum) only when PcmQueue falls below
            // 450ms (e.g. after extreme rapid pause/resume spam). Refills safely
            // without ever tripping CoreMedia's +/-100ms anomaly rejection.
            quantumTicks = static_cast<double>(qpcFreq) * 0.0096;
            dacTrackActive = false;
        } else if (self->callbacks_.clockFeed) {
            if (const auto* feed = self->callbacks_.clockFeed(self->callbacks_.context)) {
                WasapiClockSnapshot snap{};
                LARGE_INTEGER curLi{};
                QueryPerformanceCounter(&curLi);
                double heardSec = 0.0;
                if (feed->TryRead(snap) && snap.running && snap.positionValid &&
                    ComputeHeardSeconds(snap, curLi.QuadPart, heardSec)) {
                    if (!dacTrackActive || snap.mediaGeneration != dacTrackGen) {
                        dacTrackActive = true;
                        dacTrackGen = snap.mediaGeneration;
                        dacBaseHeardSec = heardSec;
                        dacTrackTicks = 0;
                    } else {
                        const double dacElapsedSec = heardSec - dacBaseHeardSec;
                        const double pumpElapsedSec = static_cast<double>(dacTrackTicks) * 0.010;
                        const double phaseErrSec = pumpElapsedSec - dacElapsedSec;
                        // Positive phaseErrSec => pump slightly ahead of DAC => lengthen quantum.
                        // Clamped to +/-20 us per 10ms quantum (+/-0.2% max rate nudge).
                        const double adjustSec = std::clamp(phaseErrSec * 0.02, -0.000020, 0.000020);
                        quantumTicks = nominalQuantumTicks + adjustSec * static_cast<double>(qpcFreq);
                    }
                } else {
                    dacTrackActive = false;
                }
            }
        }

        nextDeadlineQpc += quantumTicks;
        QueryPerformanceCounter(&nowLi);
        const double remainingTicks = nextDeadlineQpc - static_cast<double>(nowLi.QuadPart);
        // If the thread was delayed more than 50ms by OS sleep/debugger, re-anchor
        // instead of bursting rapid ticks.
        if (remainingTicks < -static_cast<double>(qpcFreq) * 0.050) {
            nextDeadlineQpc = static_cast<double>(nowLi.QuadPart);
        } else if (remainingTicks > 0.0) {
            const auto wait100ns = static_cast<LONGLONG>(
                (remainingTicks * 10'000'000.0) / static_cast<double>(qpcFreq));
            if (wait100ns > 0) {
                LARGE_INTEGER dueTime{};
                dueTime.QuadPart = -wait100ns;
                if (!SetWaitableTimer(timer, &dueTime, 0, nullptr, nullptr, FALSE)) break;
                const DWORD waitResult = WaitForMultipleObjects(
                    ARRAYSIZE(waitHandles), waitHandles, FALSE, INFINITE);
                if (waitResult == WAIT_OBJECT_0) break;
                if (waitResult != WAIT_OBJECT_0 + 1) break;
            }
        } else if (WaitForSingleObject(stop, 0) == WAIT_OBJECT_0) {
            break;
        }

        self->softwareBuffer_->Tick();
        if (dacTrackActive) ++dacTrackTicks;
        const auto eventHandle = self->pumpEvent_.load(std::memory_order_acquire);
        if (eventHandle) SetEvent(eventHandle);
    }

    CancelWaitableTimer(timer);
    if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
    return 0;
}

HRESULT NativeAudioClientProxy::StartPumpThread() noexcept {
    std::lock_guard lock(innerMutex_);
    if (!pumpMode_ || pumpThread_) return S_OK;
    if (pumpEventDriven_ && !pumpEvent_.load(std::memory_order_acquire)) return AUDCLNT_E_EVENTHANDLE_NOT_SET;
    pumpStopEvent_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!pumpStopEvent_) return HRESULT_FROM_WIN32(GetLastError());
    pumpTimer_ = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                      TIMER_MODIFY_STATE | SYNCHRONIZE);
    if (!pumpTimer_) pumpTimer_ = CreateWaitableTimerW(nullptr, FALSE, nullptr);
    if (!pumpTimer_) {
        const auto error = HRESULT_FROM_WIN32(GetLastError());
        CloseHandle(pumpStopEvent_);
        pumpStopEvent_ = nullptr;
        return error;
    }
    pumpThread_ = CreateThread(nullptr, 0, &NativeAudioClientProxy::PumpThreadThunk,
                               this, 0, nullptr);
    if (!pumpThread_) {
        const auto error = HRESULT_FROM_WIN32(GetLastError());
        CloseHandle(pumpTimer_);
        pumpTimer_ = nullptr;
        CloseHandle(pumpStopEvent_);
        pumpStopEvent_ = nullptr;
        return error;
    }
    return S_OK;
}

void NativeAudioClientProxy::StopPumpThread() noexcept {
    HANDLE stop{};
    HANDLE thread{};
    {
        std::lock_guard lock(innerMutex_);
        stop = pumpStopEvent_;
        thread = pumpThread_;
    }
    if (stop) SetEvent(stop);
    if (thread) WaitForSingleObject(thread, INFINITE);
    {
        std::lock_guard lock(innerMutex_);
        if (pumpThread_ == thread) pumpThread_ = nullptr;
        if (pumpStopEvent_ == stop) pumpStopEvent_ = nullptr;
    }
    if (thread) CloseHandle(thread);
    if (stop) CloseHandle(stop);
    if (pumpTimer_) { CloseHandle(pumpTimer_); pumpTimer_ = nullptr; }
}

HRESULT NativeAudioClientProxy::PrepareForExclusiveHandoff() noexcept {
    {
        std::lock_guard lock(innerMutex_);
        // Preserve the software scheduler contract established by the actual
        // shared Initialize call. Handoff must not replace it with a guessed
        // 192/384 kHz Windows or downstream work-format assumption.
        if (pumpSampleRate_ == 0 || pumpQuantumFrames_ == 0 || pumpBufferFrames_ == 0 ||
            blockAlign_.load(std::memory_order_acquire) == 0) {
            return AUDCLNT_E_NOT_INITIALIZED;
        }
    }

    // The parent AudioUnit remains Started and the native client is not
    // Stop/Reset-ed here: those calls tear down the decoder's source clock.
    // Drop the inner client/service references while the proxy stays alive,
    // then expose a bounded no-endpoint render surface so the parent can keep
    // driving Apple's decoder without retaining the physical endpoint.
    renderState_->DetachAll();
    FinalizeExclusiveHandoff();
    {
        std::lock_guard lock(innerMutex_);
        pumpMode_ = true;
    }
    renderState_->EnableShadowAll();
    return S_OK;
}

void NativeAudioClientProxy::FinalizeExclusiveHandoff() noexcept {
    renderState_->DetachAll();
    IAudioClient* inner{};
    {
        std::lock_guard lock(innerMutex_);
        inner = inner_;
        inner_ = nullptr;
    }
    if (inner) inner->Release();
}

} // namespace ammod::audio_v2
