#pragma once

#include <cstdint>
#include <windows.h>

namespace ammod::audio_v2 {

// AUDCLNT_E_RESOURCES_INVALIDATED is not declared by every SDK version this
// project builds against, so the value stays pinned and documented here.
inline constexpr HRESULT kAudioClientResourcesInvalidated =
    static_cast<HRESULT>(0x88890026L);

// A driver-driven endpoint rebuild is transient: the endpoint device is still
// present and the same capture generation can own it again. Every other sink
// fault keeps the existing fatal path, including AUDCLNT_E_DEVICE_INVALIDATED
// (the device is gone) and AUDCLNT_E_UNSUPPORTED_FORMAT (reopening cannot fix
// the request).
inline constexpr bool IsRetryableEndpointFault(HRESULT result) noexcept {
    return result == kAudioClientResourcesInvalidated;
}

inline constexpr std::uint32_t kEndpointReopenMaxAttempts = 3;

// Delay before each attempt. The worker never sleeps through this schedule: it
// records a deadline and returns to its 50 ms wake wait, so Stop(), the UI
// switch and every transport hook stay responsive while a reopen is pending.
inline constexpr DWORD kEndpointReopenBackoffMs[kEndpointReopenMaxAttempts] = {
    150u, 300u, 500u};

inline constexpr DWORD EndpointReopenBackoffMs(std::uint32_t attemptIndex) noexcept {
    return attemptIndex < kEndpointReopenMaxAttempts
        ? kEndpointReopenBackoffMs[attemptIndex]
        : kEndpointReopenBackoffMs[kEndpointReopenMaxAttempts - 1];
}

// Every state a reopen must not disturb. A paused player, an open seek fence, a
// resume that is still prebuffering, an end-of-stream drain or an in-flight
// graph control call defers the retry instead of starting an endpoint behind
// the user's intent.
struct EndpointReopenGate final {
    bool uiEnabled{};
    bool graphBound{};
    bool phaseActive{};
    bool userPaused{};
    bool graphPaused{};
    bool seekFenced{};
    bool resumePrebufferPending{};
    bool endOfStreamDrainPending{};
    bool streamingDrainPending{};
    bool graphControlPending{};
    bool workerStopping{};
};

inline constexpr bool CanReopenEndpoint(const EndpointReopenGate& gate) noexcept {
    return gate.uiEnabled && gate.graphBound && gate.phaseActive &&
        !gate.userPaused && !gate.graphPaused && !gate.seekFenced &&
        !gate.resumePrebufferPending && !gate.endOfStreamDrainPending &&
        !gate.streamingDrainPending && !gate.graphControlPending &&
        !gate.workerStopping;
}

// Scheduling state for one retry sequence. Deliberately free of WASAPI calls so
// the decision logic is exercised without an endpoint.
struct EndpointRecoveryState final {
    std::uint32_t attempts{};     // reopen attempts already issued
    ULONGLONG nextAttemptTick{};  // GetTickCount64 deadline for the next attempt
    HRESULT firstError{S_OK};     // original fault, kept for the final report
    bool active{};

    bool Active() const noexcept { return active; }

    // Arms a sequence for a retryable fault observed at `now`. The first
    // attempt waits one backoff interval, matching the previous behaviour.
    void Begin(ULONGLONG now, HRESULT fault) noexcept {
        attempts = 0;
        firstError = fault;
        nextAttemptTick = now + EndpointReopenBackoffMs(0);
        active = true;
    }

    void Reset() noexcept {
        attempts = 0;
        nextAttemptTick = 0;
        firstError = S_OK;
        active = false;
    }

    bool Due(ULONGLONG now) const noexcept {
        return active && now >= nextAttemptTick;
    }

    // Records one failed attempt and reports whether another is allowed. A
    // non-transient reopen failure ends the sequence immediately instead of
    // burning the remaining backoff.
    bool OnAttemptFailed(ULONGLONG now, HRESULT error) noexcept {
        ++attempts;
        if (!IsRetryableEndpointFault(error) || attempts >= kEndpointReopenMaxAttempts) {
            active = false;
            return false;
        }
        nextAttemptTick = now + EndpointReopenBackoffMs(attempts);
        return true;
    }

    void OnAttemptSucceeded() noexcept { Reset(); }
};

} // namespace ammod::audio_v2
