#pragma once

#include <algorithm>
#include <atomic>
#include <cstdint>

namespace ammod::audio_v2 {

// Read-only hardware playback clock snapshot published by WasapiExclusiveSink.
// Consumed strictly read-only by:
//   1. NativeAudioClientProxy's QPC deadline pump (gentle +/-0.2% crystal lock),
//   2. AudioQueueClockSync (projects true DAC heard time onto CoreMedia).
// Neither consumer ever mutates audio queues, bindings, or sink lifecycle.
struct WasapiClockSnapshot final {
    std::uint64_t mediaGeneration{};
    std::uint32_t sampleRate{};
    std::uint32_t bufferFrames{};
    std::uint32_t streamLatencyFrames{};
    std::uint64_t clockFrequency{};
    std::uint64_t positionTicks{};
    std::uint64_t clockGapTicks{};
    std::uint64_t silencePrimeFrames{};
    std::uint64_t submittedFrames{};
    std::int64_t positionQpc{};
    std::int64_t startQpc{};
    std::int64_t qpcFrequency{};
    bool running{};
    bool paused{};
    bool positionValid{};
    bool opening{};
};

// Computes the true media time (in seconds) heard at the physical DAC at nowQpc.
// Returns false if the snapshot does not represent an active or paused stream.
inline bool ComputeHeardSeconds(const WasapiClockSnapshot& snap,
                                std::int64_t nowQpc,
                                double& outHeardSec) noexcept {
    outHeardSec = 0.0;
    if ((!snap.running && !snap.paused) || snap.sampleRate == 0 ||
        snap.clockFrequency == 0 || snap.qpcFrequency <= 0) {
        return false;
    }

    double dacSec = 0.0;
    if (snap.positionValid) {
        const std::uint64_t playedTicks =
            snap.positionTicks > snap.clockGapTicks
                ? (snap.positionTicks - snap.clockGapTicks)
                : 0ull;
        dacSec = static_cast<double>(playedTicks) / static_cast<double>(snap.clockFrequency);
        if (snap.running && nowQpc > snap.positionQpc) {
            const double dt = static_cast<double>(nowQpc - snap.positionQpc) /
                              static_cast<double>(snap.qpcFrequency);
            // Bound extrapolation so a stalled/paused render thread cannot run away.
            dacSec += std::clamp(dt, 0.0, 0.25);
        }
    } else if (snap.running && snap.startQpc > 0 && nowQpc >= snap.startQpc) {
        const double dt = static_cast<double>(nowQpc - snap.startQpc) /
                          static_cast<double>(snap.qpcFrequency);
        dacSec = std::clamp(dt, 0.0, 0.25);
    }

    // IAudioClock::GetPosition() on WASAPI exclusive already accounts for the
    // DMA buffer currently queued ahead of the playback cursor (verified live:
    // submitted - pos == 1 buffer period). Only subtract any explicit leading
    // silence prime frame block (used on post-pause reopen).
    const double silenceSec =
        static_cast<double>(snap.silencePrimeFrames) / static_cast<double>(snap.sampleRate);
    outHeardSec = std::max(0.0, dacSec - silenceSec);
    return true;
}

// Wait-free seqlock publisher/reader for WasapiClockSnapshot.
class WasapiClockFeed final {
public:
    WasapiClockFeed() noexcept = default;
    WasapiClockFeed(const WasapiClockFeed&) = delete;
    WasapiClockFeed& operator=(const WasapiClockFeed&) = delete;

    void Publish(const WasapiClockSnapshot& snapshot) noexcept {
        const auto seq = seq_.load(std::memory_order_relaxed);
        seq_.store(seq + 1u, std::memory_order_release);
        std::atomic_thread_fence(std::memory_order_acq_rel);
        snapshot_ = snapshot;
        std::atomic_thread_fence(std::memory_order_release);
        seq_.store(seq + 2u, std::memory_order_release);
    }

    bool TryRead(WasapiClockSnapshot& out) const noexcept {
        for (int attempt = 0; attempt < 8; ++attempt) {
            const auto s1 = seq_.load(std::memory_order_acquire);
            if ((s1 & 1u) != 0u) continue;
            const WasapiClockSnapshot copy = snapshot_;
            std::atomic_thread_fence(std::memory_order_acquire);
            const auto s2 = seq_.load(std::memory_order_acquire);
            if (s1 == s2) {
                out = copy;
                return true;
            }
        }
        return false;
    }

    void Clear() noexcept {
        Publish(WasapiClockSnapshot{});
    }

private:
    std::atomic<std::uint64_t> seq_{0};
    WasapiClockSnapshot snapshot_{};
};

} // namespace ammod::audio_v2
