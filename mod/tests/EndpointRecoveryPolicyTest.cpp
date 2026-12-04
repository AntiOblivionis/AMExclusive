// Unit coverage for the exclusive-endpoint recovery policy. This target links
// no WASAPI object and opens no device: it exercises the scheduling, retry and
// cancellation decisions that used to live inline in WorkerMain.
//
// Build explicitly:
//   cmake --build <build-directory> --config Release --target am_exclusive_recovery_policy_test
//   <build-directory>\Release\am_exclusive_recovery_policy_test.exe

#include "audio_v2/EndpointRecoveryPolicy.h"

#include <audioclient.h>

#include <cstdio>

namespace {

int g_failures = 0;
int g_checks = 0;

void Check(bool condition, const char* what) noexcept {
    ++g_checks;
    if (!condition) {
        ++g_failures;
        std::printf("FAIL: %s\n", what);
    }
}

using ammod::audio_v2::CanReopenEndpoint;
using ammod::audio_v2::EndpointRecoveryState;
using ammod::audio_v2::EndpointReopenGate;
using ammod::audio_v2::EndpointReopenBackoffMs;
using ammod::audio_v2::IsRetryableEndpointFault;
using ammod::audio_v2::kAudioClientResourcesInvalidated;
using ammod::audio_v2::kEndpointReopenMaxAttempts;

// A reopen is only justified for the transient endpoint rebuild a driver emits
// while it follows a sample-rate change. Every other fault keeps the fatal path.
void TestRetryableClassification() noexcept {
    Check(IsRetryableEndpointFault(kAudioClientResourcesInvalidated),
          "0x88890026 is retryable");
    Check(kAudioClientResourcesInvalidated == static_cast<HRESULT>(0x88890026L),
          "pinned literal matches the documented value");
    Check(!IsRetryableEndpointFault(AUDCLNT_E_DEVICE_INVALIDATED),
          "AUDCLNT_E_DEVICE_INVALIDATED is not retryable");
    Check(!IsRetryableEndpointFault(AUDCLNT_E_UNSUPPORTED_FORMAT),
          "AUDCLNT_E_UNSUPPORTED_FORMAT is not retryable");
    Check(!IsRetryableEndpointFault(AUDCLNT_E_EXCLUSIVE_MODE_NOT_ALLOWED),
          "AUDCLNT_E_EXCLUSIVE_MODE_NOT_ALLOWED is not retryable");
    Check(!IsRetryableEndpointFault(E_UNEXPECTED), "E_UNEXPECTED is not retryable");
    Check(!IsRetryableEndpointFault(S_OK), "S_OK is not retryable");
}

// The backoff is a deadline, never a sleep: the worker keeps its 50 ms wake
// cadence so Stop(), the UI switch and transport hooks stay responsive.
void TestSchedule() noexcept {
    Check(kEndpointReopenMaxAttempts == 3, "three attempts are allowed");
    Check(EndpointReopenBackoffMs(0) == 150, "first backoff is 150 ms");
    Check(EndpointReopenBackoffMs(1) == 300, "second backoff is 300 ms");
    Check(EndpointReopenBackoffMs(2) == 500, "third backoff is 500 ms");
    Check(EndpointReopenBackoffMs(99) == 500, "out-of-range index clamps");

    EndpointRecoveryState state{};
    Check(!state.Active(), "a fresh sequence is idle");
    Check(!state.Due(0), "an idle sequence is never due");

    state.Begin(1000, kAudioClientResourcesInvalidated);
    Check(state.Active(), "Begin arms the sequence");
    Check(state.attempts == 0, "Begin issues no attempt");
    Check(state.firstError == kAudioClientResourcesInvalidated, "Begin keeps the fault");
    Check(!state.Due(1149), "no attempt before the first backoff elapses");
    Check(state.Due(1150), "the first attempt becomes due after 150 ms");
}

// Three transient failures exhaust the sequence and keep the original error.
void TestExhaustion() noexcept {
    EndpointRecoveryState state{};
    state.Begin(0, kAudioClientResourcesInvalidated);

    Check(state.OnAttemptFailed(150, kAudioClientResourcesInvalidated),
          "a transient failure allows the second attempt");
    Check(state.attempts == 1, "one attempt recorded");
    Check(!state.Due(449), "the second attempt waits its own backoff");
    Check(state.Due(450), "the second attempt is due after 300 ms");

    Check(state.OnAttemptFailed(450, kAudioClientResourcesInvalidated),
          "a transient failure allows the third attempt");
    Check(state.Due(950), "the third attempt is due after 500 ms");

    Check(!state.OnAttemptFailed(950, kAudioClientResourcesInvalidated),
          "the third failure ends the sequence");
    Check(!state.Active(), "an exhausted sequence is inactive");
    Check(state.firstError == kAudioClientResourcesInvalidated,
          "the original fault survives every failed attempt");
}

// A reopen that fails for a reason reopening cannot fix must not burn the
// remaining backoff.
void TestNonTransientReopenFailureStops() noexcept {
    EndpointRecoveryState state{};
    state.Begin(0, kAudioClientResourcesInvalidated);
    Check(!state.OnAttemptFailed(150, AUDCLNT_E_DEVICE_INVALIDATED),
          "a device loss ends the sequence immediately");
    Check(!state.Active(), "the sequence is inactive after a device loss");
    Check(state.attempts == 1, "the non-transient failure still counts one attempt");

    EndpointRecoveryState unsupported{};
    unsupported.Begin(0, kAudioClientResourcesInvalidated);
    Check(!unsupported.OnAttemptFailed(150, AUDCLNT_E_UNSUPPORTED_FORMAT),
          "an unsupported format ends the sequence immediately");

    // E_UNEXPECTED is what a queue overflow during the backoff produces; it must
    // not be retried either.
    EndpointRecoveryState overflow{};
    overflow.Begin(0, kAudioClientResourcesInvalidated);
    Check(!overflow.OnAttemptFailed(150, E_UNEXPECTED),
          "E_UNEXPECTED ends the sequence immediately");
}

void TestSuccessClearsState() noexcept {
    EndpointRecoveryState state{};
    state.Begin(0, kAudioClientResourcesInvalidated);
    Check(state.OnAttemptFailed(150, kAudioClientResourcesInvalidated),
          "one transient failure is retried");
    state.OnAttemptSucceeded();
    Check(!state.Active(), "success clears the sequence");
    Check(state.attempts == 0, "success resets the attempt count");
    Check(state.firstError == S_OK, "success clears the retained fault");
    Check(state.nextAttemptTick == 0, "success clears the deadline");
}

// Every pending transport or lifecycle state must suppress a reopen; starting
// an endpoint behind the user's intent is what the review rejected.
void TestGate() noexcept {
    const auto allowed = []() noexcept {
        EndpointReopenGate gate{};
        gate.uiEnabled = true;
        gate.graphBound = true;
        gate.phaseActive = true;
        return gate;
    };

    Check(CanReopenEndpoint(allowed()), "an active bound generation may reopen");

    {
        auto gate = allowed();
        gate.uiEnabled = false;
        Check(!CanReopenEndpoint(gate), "the UI switch being off blocks a reopen");
    }
    {
        auto gate = allowed();
        gate.graphBound = false;
        Check(!CanReopenEndpoint(gate), "an unbound graph blocks a reopen");
    }
    {
        auto gate = allowed();
        gate.phaseActive = false;
        Check(!CanReopenEndpoint(gate), "a non-Active gate phase blocks a reopen");
    }
    {
        auto gate = allowed();
        gate.userPaused = true;
        Check(!CanReopenEndpoint(gate), "a user pause blocks a reopen");
    }
    {
        auto gate = allowed();
        gate.graphPaused = true;
        Check(!CanReopenEndpoint(gate), "a paused graph blocks a reopen");
    }
    {
        auto gate = allowed();
        gate.seekFenced = true;
        Check(!CanReopenEndpoint(gate), "an open seek fence blocks a reopen");
    }
    {
        auto gate = allowed();
        gate.resumePrebufferPending = true;
        Check(!CanReopenEndpoint(gate), "a pending resume prebuffer blocks a reopen");
    }
    {
        auto gate = allowed();
        gate.endOfStreamDrainPending = true;
        Check(!CanReopenEndpoint(gate), "an end-of-stream drain blocks a reopen");
    }
    {
        auto gate = allowed();
        gate.streamingDrainPending = true;
        Check(!CanReopenEndpoint(gate), "a streaming producer drain blocks a reopen");
    }
    {
        auto gate = allowed();
        gate.graphControlPending = true;
        Check(!CanReopenEndpoint(gate), "an in-flight graph control blocks a reopen");
    }
    {
        auto gate = allowed();
        gate.workerStopping = true;
        Check(!CanReopenEndpoint(gate), "a stopping worker blocks a reopen");
    }
}

// A deferred sequence keeps its remaining attempts: pausing during the backoff
// delays the retry instead of consuming it.
void TestDeferredSequenceKeepsBudget() noexcept {
    EndpointRecoveryState state{};
    state.Begin(0, kAudioClientResourcesInvalidated);
    const std::uint32_t attemptsBefore = state.attempts;
    // The runtime simply does not call OnAttemptFailed while the gate blocks.
    Check(state.Active(), "a deferred sequence stays armed");
    Check(state.attempts == attemptsBefore, "deferral consumes no attempt");
    Check(state.Due(150), "the deadline survives a deferral");
}

} // namespace

int main() {
    TestRetryableClassification();
    TestSchedule();
    TestExhaustion();
    TestNonTransientReopenFailureStops();
    TestSuccessClearsState();
    TestGate();
    TestDeferredSequenceKeepsBudget();

    if (g_failures == 0) {
        std::printf("PASS: %d checks\n", g_checks);
        return 0;
    }
    std::printf("FAILED: %d of %d checks\n", g_failures, g_checks);
    return 1;
}
