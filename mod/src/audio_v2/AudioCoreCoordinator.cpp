#include "AudioCoreCoordinator.h"

#include <new>

namespace ammod::audio_v2 {
namespace {

std::wstring ResolveModIniPath() {
    HMODULE module{};
    if (!GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&ResolveModIniPath), &module) ||
        !module) {
        return {};
    }
    wchar_t path[MAX_PATH]{};
    const DWORD len = GetModuleFileNameW(module, path, static_cast<DWORD>(std::size(path)));
    if (!len || len >= std::size(path)) return {};
    std::wstring iniPath(path, len);
    const auto slash = iniPath.find_last_of(L"\\/");
    if (slash == std::wstring::npos) return {};
    iniPath.resize(slash + 1);
    iniPath += L"am-exclusive.ini";
    return iniPath;
}

std::uint32_t ReadReopenSilencePrerollMs() noexcept {
    constexpr std::uint32_t kDefaultMs = 0u;
    constexpr std::uint32_t kMaxMs = 10000u;
    try {
        const auto iniPath = ResolveModIniPath();
        if (iniPath.empty()) return kDefaultMs;
        const UINT configured = GetPrivateProfileIntW(
            L"mod", L"reopen_silence_preroll_ms", kDefaultMs, iniPath.c_str());
        return configured > kMaxMs ? kMaxMs : static_cast<std::uint32_t>(configured);
    } catch (...) {
        return kDefaultMs;
    }
}

std::size_t ResolveQueueCapacity(std::size_t baseCapacity,
                                 std::uint32_t sampleRate) noexcept {
    constexpr std::size_t kMinCapacity = 256u;
    constexpr std::size_t kMaxCapacity = 4096u;
    if (baseCapacity < kMinCapacity) return baseCapacity;
    try {
        const auto iniPath = ResolveModIniPath();
        if (!iniPath.empty()) {
            const UINT overrideBlocks = GetPrivateProfileIntW(
                L"mod", L"queue_capacity_blocks", 0u, iniPath.c_str());
            if (overrideBlocks > 0u) {
                const std::size_t clamped = static_cast<std::size_t>(overrideBlocks);
                if (clamped < kMinCapacity) return kMinCapacity;
                return clamped > kMaxCapacity ? kMaxCapacity : clamped;
            }
        }
    } catch (...) {
    }
    const std::uint32_t prerollMs = ReadReopenSilencePrerollMs();
    if (prerollMs == 0u || sampleRate == 0u) return baseCapacity;
    const std::uint64_t prerollFrames =
        (static_cast<std::uint64_t>(sampleRate) * prerollMs + 999u) / 1000u;
    const std::uint64_t extraBlocks =
        ((prerollFrames + 1023u) / 1024u * 3u + 1u) / 2u;
    const std::size_t total = baseCapacity + static_cast<std::size_t>(extraBlocks);
    return total > kMaxCapacity ? kMaxCapacity : total;
}

} // namespace


AudioCoreCoordinator::AudioCoreCoordinator() noexcept
    : outputGate_(gate_) {}

AudioCoreCoordinator::~AudioCoreCoordinator() {
    Disable();
}

HRESULT AudioCoreCoordinator::Enable(const AudioCoreCoordinatorConfig& config) noexcept {
    // Enable may follow a runtime-side retirement that already closed this
    // coordinator. Keep Disable() as the safety boundary, but make the no-op
    // case cheap so one Apple graph transition cannot multiply Stop/Close
    // work through Runtime -> Coordinator -> Sink layers.
    Disable();
    if (!IsValidFormat(config.sink.format) || config.queueCapacity == 0 ||
        config.mediaGeneration == 0) {
        return E_INVALIDARG;
    }

    sourceReadyEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!sourceReadyEvent_) return HRESULT_FROM_WIN32(GetLastError());

    gate_.SetUiEnabled(true);
    const auto token = gate_.BeginCapture();
    if (!token) {
        gate_.SetUiEnabled(false);
        CloseHandle(sourceReadyEvent_);
        sourceReadyEvent_ = nullptr;
        return E_UNEXPECTED;
    }
    const std::size_t effectiveQueueCapacity =
        ResolveQueueCapacity(config.queueCapacity, config.sink.format.sampleRate);
    try {
        queue_ = std::make_unique<PcmQueue>(effectiveQueueCapacity);
    } catch (const std::bad_alloc&) {
        gate_.SetUiEnabled(false);
        CloseHandle(sourceReadyEvent_);
        sourceReadyEvent_ = nullptr;
        return E_OUTOFMEMORY;
    }

    config_ = config;
    config_.queueCapacity = effectiveQueueCapacity;
    sourceFormat_ = config.sink.format;
    config_.sink.sourceReadyEvent = sourceReadyEvent_;
    token_ = *token;
    nextSequence_ = 0;
    verifier_.Reset(sourceFormat_, config_.mediaGeneration);
    BitPerfectVerifier* verifier =
        config_.verifyBitPerfect &&
        config_.mappingPolicy == PcmMappingPolicy::ExactSourceInteger
            ? &verifier_ : nullptr;
    source_.emplace(*queue_, sourceFormat_, config_.mediaGeneration,
                    verifier, config_.mappingPolicy);
    capturedFrames_.store(0, std::memory_order_release);
    droppedFrames_.store(0, std::memory_order_release);
    return S_OK;
}

void AudioCoreCoordinator::Disable() noexcept {
    if (!gate_.UiEnabled() && !queue_ && !source_ && !sourceReadyEvent_ &&
        sink_.State() == WasapiSinkState::Closed) {
        return;
    }

    // Invalidate the callback token first. The hook owner must quiesce the P0
    // callback before this method is called; only then is consumer-side Clear
    // safe under the SPSC contract.
    outputGate_.Reset();
    gate_.SetUiEnabled(false);
    if (sourceReadyEvent_) SetEvent(sourceReadyEvent_);
    sink_.Stop();
    sink_.Close();
    resampledSource_.Reset();
    source_.reset();
    if (queue_) queue_->Clear();
    queue_.reset();
    if (sourceReadyEvent_) {
        CloseHandle(sourceReadyEvent_);
        sourceReadyEvent_ = nullptr;
    }
    token_ = {};
    nextSequence_ = 0;
}

bool AudioCoreCoordinator::PushResult(bool pushed, std::uint32_t frames) noexcept {
    if (pushed) {
        capturedFrames_.fetch_add(frames, std::memory_order_relaxed);
        // The producer notification exists only to restart a sink that had to
        // stop for source starvation. Signaling it for every healthy P0 block
        // needlessly wakes the real-time render thread at producer cadence.
        if (sourceReadyEvent_ && sink_.WaitingForSource()) SetEvent(sourceReadyEvent_);
    } else {
        droppedFrames_.fetch_add(frames, std::memory_order_relaxed);
        gate_.Fail(token_);
    }
    return pushed;
}

bool AudioCoreCoordinator::PushP0Interleaved(std::uint64_t firstFrame,
                                             const float* interleaved,
                                             std::uint32_t frames,
                                             bool discontinuity,
                                             bool endOfStream) noexcept {
    if (!queue_ || !gate_.CanCapture(token_)) {
        droppedFrames_.fetch_add(frames, std::memory_order_relaxed);
        return false;
    }
    const bool pushed = queue_->TryPush(sourceFormat_, config_.mediaGeneration,
                                        nextSequence_, firstFrame, interleaved, frames,
                                        discontinuity, endOfStream);
    return PushResult(pushed, frames);
}

bool AudioCoreCoordinator::PushP0Planar(std::uint64_t firstFrame,
                                        const float* left,
                                        const float* right,
                                        std::uint32_t frames,
                                        bool discontinuity,
                                        bool endOfStream) noexcept {
    if (!queue_ || !gate_.CanCapture(token_)) {
        droppedFrames_.fetch_add(frames, std::memory_order_relaxed);
        return false;
    }
    const bool pushed = queue_->TryPushPlanar(sourceFormat_, config_.mediaGeneration,
                                              nextSequence_, firstFrame, left, right, frames,
                                              discontinuity, endOfStream);
    return PushResult(pushed, frames);
}

HRESULT AudioCoreCoordinator::OpenEndpoint() noexcept {
    if (!queue_ || !source_ || !gate_.CanOpenEndpoint(token_)) return E_UNEXPECTED;
    if (queue_->Size() == 0) return E_PENDING;

    HRESULT hr = sink_.Open(config_.sink);
    if (SUCCEEDED(hr) && IsConverting()) {
        hr = resampledSource_.Configure(*source_, sourceFormat_, sink_.Format(),
                                         sink_.BufferFrames());
    }
    if (FAILED(hr)) {
        sink_.Close();
        resampledSource_.Reset();
        outputGate_.Reset();
        gate_.Fail(token_);
        return hr;
    }
    if (!gate_.MarkPrebuffered(token_)) {
        sink_.Close();
        outputGate_.Reset();
        gate_.Fail(token_);
        return E_UNEXPECTED;
    }
    return S_OK;
}

HRESULT AudioCoreCoordinator::Start() noexcept {
    if (!source_ || !gate_.CanMutateAudio(token_) ||
        gate_.Phase() != AudioCoreGatePhase::Prebuffered) {
        return E_UNEXPECTED;
    }
    const HRESULT hr = sink_.Start(ActiveSource());
    if (FAILED(hr)) {
        outputGate_.Reset();
        sink_.Close();
        gate_.Fail(token_);
        return hr;
    }
    if (!outputGate_.CommitCutover(token_)) {
        sink_.Stop();
        sink_.Close();
        outputGate_.Rollback(token_);
        return E_UNEXPECTED;
    }
    return S_OK;
}

void AudioCoreCoordinator::PauseEndpoint() noexcept {
    if (gate_.Phase() == AudioCoreGatePhase::Active &&
        sink_.State() == WasapiSinkState::Running) {
        sink_.Pause();
    }
}

HRESULT AudioCoreCoordinator::ResumeEndpoint() noexcept {
    if (!source_ || gate_.Phase() != AudioCoreGatePhase::Active) return E_UNEXPECTED;
    if (sink_.State() == WasapiSinkState::Running) return S_OK;
    if (sink_.State() != WasapiSinkState::Open) return E_UNEXPECTED;
    return sink_.Start(ActiveSource());
}

HRESULT AudioCoreCoordinator::ReopenEndpoint() noexcept {
    if (!queue_ || !source_ || gate_.Phase() != AudioCoreGatePhase::Active) {
return E_UNEXPECTED;
}
sink_.Stop();
sink_.Close();
resampledSource_.Reset();
    auto reopenConfig = config_.sink;
    reopenConfig.silencePrerollMs = ReadReopenSilencePrerollMs();
HRESULT hr = sink_.Open(reopenConfig);
    if (SUCCEEDED(hr) && IsConverting()) {
        hr = resampledSource_.Configure(*source_, sourceFormat_, sink_.Format(),
                                        sink_.BufferFrames());
    }
    if (FAILED(hr)) {
        sink_.Close();
        resampledSource_.Reset();
        return hr;
    }
    hr = sink_.Start(ActiveSource());
    if (FAILED(hr)) {
        sink_.Close();
        resampledSource_.Reset();
        return hr;
    }
    return S_OK;
}

IIntegerPcmSource& AudioCoreCoordinator::ActiveSource() noexcept {
    return IsConverting()
        ? static_cast<IIntegerPcmSource&>(resampledSource_)
        : static_cast<IIntegerPcmSource&>(*source_);
}

bool AudioCoreCoordinator::ShouldSuppressNative() const noexcept {
    // The exclusive client remains the sole endpoint owner during a recoverable
    // P0/network wait.  It is stopped without acquiring a buffer and resumed
    // only after a complete source buffer is available.  Reopening Apple's
    // native path here would create a second owner while the exclusive client
    // is still initialized, and would advance Apple's timeline past the P0
    // frames waiting in this generation.
    return outputGate_.ShouldSuppress(token_);
}

const AudioCoreCoordinatorStats AudioCoreCoordinator::Stats() const noexcept {
    AudioCoreCoordinatorStats stats{};
    stats.capturedFrames = capturedFrames_.load(std::memory_order_acquire);
    stats.droppedFrames = droppedFrames_.load(std::memory_order_acquire);
    if (source_) stats.source = source_->Stats();
    return stats;
}

} // namespace ammod::audio_v2
