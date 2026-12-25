#pragma once

#include "WasapiClockSnapshot.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <deque>
#include <mutex>
#include <unordered_map>

namespace ammod::audio_v2 {

enum class AudioQueueState : std::uint8_t {
    Unknown = 0,
    Created,
    Primed,
    Starting,
    Started,
    Paused,
    Stopped,
    Disposed,
};

struct AudioQueueConverterInfo final {
    void* aq{};
    AudioQueueState state{AudioQueueState::Unknown};
    std::uint64_t creationSeq{};
    std::uint64_t startSeq{};
    double streamSampleRate{};
};

// Public-API AudioQueue lifecycle, converter ownership, and exact per-buffer
// trim ledger (zero private RVAs).
//
// Threading:
//   - AudioQueue* API detours update lifecycle & enqueue trim counts.
//   - AudioConverter* detours bind converter <-> aq deterministically while a
//     thread-local ScopedAqContext is active (inside AudioQueueNewOutput,
//     AudioQueueSetProperty, AudioQueuePrime, AudioQueueStart).
//   - OnPcmOutput / StagePendingPcm calls ConsumeTrimmedSlice() on the decoder
//     thread; when no trim is pending, a single relaxed atomic check skips the
//     mutex completely.
class AudioQueueLedger final {
public:
    struct TrimBufferEntry final {
        std::uint64_t rawFrames{};    // 0 if unknown (only trimStart applies)
        std::uint64_t trimStart{};
        std::uint64_t trimEnd{};
        std::uint64_t consumedRaw{};
    };

    struct QueueRecord final {
        void* aq{};
        void* converter{};
        std::uint64_t creationSeq{};
        std::uint64_t startSeq{};
        double streamSampleRate{};
        std::uint32_t framesPerPacket{};
        std::uint32_t formatId{};
        AudioQueueState state{AudioQueueState::Created};
        std::int64_t lastStartQpc{};
        std::uint64_t boundMediaGeneration{};
        double lastHeardMediaSec{};
        std::deque<TrimBufferEntry> trimQueue;
        std::uint64_t pendingSimpleTrimStart{};
    };

    class ScopedAqContext final {
    public:
        explicit ScopedAqContext(void* aq) noexcept : previous_(CurrentAqContext()) {
            CurrentAqContext() = aq;
        }
        ~ScopedAqContext() noexcept { CurrentAqContext() = previous_; }
        ScopedAqContext(const ScopedAqContext&) = delete;
        ScopedAqContext& operator=(const ScopedAqContext&) = delete;

    private:
        void* previous_{};
    };

    static void*& CurrentAqContext() noexcept {
        static thread_local void* current{};
        return current;
    }

    // Tracks a newly created AudioQueue from AudioQueueNewOutput.
    std::uint64_t OnQueueCreated(void* aq, double sampleRate, std::uint32_t formatId,
                                 std::uint32_t framesPerPacket,
                                 void* createdConverter = nullptr) noexcept {
        if (!aq) return 0;
        std::lock_guard lock(mutex_);
        const auto seq = ++nextCreationSeq_;
        auto& rec = queues_[aq];
        if (rec.converter) {
            auto cit = converterToAq_.find(rec.converter);
            if (cit != converterToAq_.end() && cit->second == aq) {
                converterToAq_.erase(cit);
            }
        }
        rec = QueueRecord{};
        rec.aq = aq;
        rec.creationSeq = seq;
        rec.streamSampleRate = sampleRate;
        rec.formatId = formatId;
        rec.framesPerPacket = framesPerPacket;
        rec.state = AudioQueueState::Created;
        if (createdConverter) {
            LinkConverterLocked(aq, createdConverter);
        }
        return seq;
    }

    // Deterministically binds converter <-> aq when invoked inside a
    // ScopedAqContext (AudioQueueNewOutput / SetProperty / Prime / Start).
    void BindConverterToCurrentAq(void* converter) noexcept {
        void* aq = CurrentAqContext();
        if (!aq || !converter) return;
        BindConverterToAq(aq, converter);
    }

    void BindConverterToAq(void* aq, void* converter) noexcept {
        if (!aq || !converter) return;
        std::lock_guard lock(mutex_);
        LinkConverterLocked(aq, converter);
    }

    // Records exact trim parameters from public AudioQueueEnqueueBufferWithParameters.
    void OnQueueEnqueue(void* aq, std::uint32_t numPackets,
                        std::uint64_t variableTotalFrames,
                        std::uint32_t trimStart, std::uint32_t trimEnd) noexcept {
        if (!aq) return;
        std::lock_guard lock(mutex_);
        auto it = queues_.find(aq);
        if (it == queues_.end()) return;
        auto& rec = it->second;

        std::uint64_t rawFrames = variableTotalFrames;
        if (rawFrames == 0 && numPackets != 0 && rec.framesPerPacket != 0) {
            rawFrames = static_cast<std::uint64_t>(numPackets) *
                        static_cast<std::uint64_t>(rec.framesPerPacket);
        }

        if (trimStart == 0 && trimEnd == 0 && rec.trimQueue.empty()) {
            return; // Fast steady-state path: no trim metadata to track.
        }

        if (rawFrames != 0) {
            if (rec.trimQueue.size() >= 4096u) {
                return;
            }
            // Clamp defensively so corrupted metadata cannot underflow.
            const std::uint64_t effStart = std::min<std::uint64_t>(trimStart, rawFrames);
            const std::uint64_t effEnd = std::min<std::uint64_t>(trimEnd, rawFrames - effStart);
            rec.trimQueue.push_back(TrimBufferEntry{rawFrames, effStart, effEnd, 0});
            hasPendingTrim_.store(true, std::memory_order_release);
        } else if (trimStart != 0) {
            rec.pendingSimpleTrimStart += trimStart;
            hasPendingTrim_.store(true, std::memory_order_release);
        }
    }

    void OnQueuePrimed(void* aq) noexcept {
        if (!aq) return;
        std::lock_guard lock(mutex_);
        auto it = queues_.find(aq);
        if (it == queues_.end()) return;
        if (it->second.state == AudioQueueState::Created ||
            it->second.state == AudioQueueState::Paused) {
            it->second.state = AudioQueueState::Primed;
        }
    }

    // Marks an AudioQueue as Starting BEFORE original AudioQueueStart runs
    // (which synchronously calls AudioUnitInitialize + AudioOutputUnitStart).
    // This lets converter ranking uniquely prefer the Starting queue over any
    // coexisting orphan/prefetched Created queue right inside AudioUnitInitialize.
    void OnQueueStarting(void* aq) noexcept {
        if (!aq) return;
        std::lock_guard lock(mutex_);
        auto it = queues_.find(aq);
        if (it == queues_.end()) return;
        if (it->second.state != AudioQueueState::Started &&
            it->second.state != AudioQueueState::Disposed) {
            it->second.state = AudioQueueState::Starting;
        }
    }

    void OnQueueStartFailed(void* aq) noexcept {
        if (!aq) return;
        std::lock_guard lock(mutex_);
        auto it = queues_.find(aq);
        if (it == queues_.end()) return;
        if (it->second.state == AudioQueueState::Starting) {
            it->second.state = AudioQueueState::Primed;
        }
    }

    std::uint64_t OnQueueStarted(void* aq, std::int64_t nowQpc,
                                 void*& outConverter) noexcept {
        outConverter = nullptr;
        if (!aq) return 0;
        std::lock_guard lock(mutex_);
        auto it = queues_.find(aq);
        if (it == queues_.end()) return 0;
        auto& rec = it->second;
        const auto seq = ++nextStartSeq_;
        rec.startSeq = seq;
        rec.state = AudioQueueState::Started;
        rec.lastStartQpc = nowQpc;
        latestStartedAq_ = aq;
        latestStartSeq_.store(seq, std::memory_order_release);
        outConverter = rec.converter;
        return seq;
    }

    void OnQueuePaused(void* aq, void*& outConverter) noexcept {
        outConverter = nullptr;
        if (!aq) return;
        std::lock_guard lock(mutex_);
        auto it = queues_.find(aq);
        if (it == queues_.end()) return;
        it->second.state = AudioQueueState::Paused;
        outConverter = it->second.converter;
    }

    void OnQueueStopped(void* aq, void*& outConverter) noexcept {
        outConverter = nullptr;
        if (!aq) return;
        std::lock_guard lock(mutex_);
        auto it = queues_.find(aq);
        if (it == queues_.end()) return;
        it->second.state = AudioQueueState::Stopped;
        it->second.trimQueue.clear();
        it->second.pendingSimpleTrimStart = 0;
        outConverter = it->second.converter;
        if (latestStartedAq_ == aq) latestStartedAq_ = nullptr;
        RecomputePendingTrimFlagLocked();
    }

    void OnQueueReset(void* aq) noexcept {
        if (!aq) return;
        std::lock_guard lock(mutex_);
        auto it = queues_.find(aq);
        if (it == queues_.end()) return;
        it->second.trimQueue.clear();
        it->second.pendingSimpleTrimStart = 0;
        RecomputePendingTrimFlagLocked();
    }

    void OnQueueDisposed(void* aq, void*& outConverter) noexcept {
        outConverter = nullptr;
        if (!aq) return;
        std::lock_guard lock(mutex_);
        auto it = queues_.find(aq);
        if (it == queues_.end()) return;
        outConverter = it->second.converter;
        if (outConverter) {
            auto cit = converterToAq_.find(outConverter);
            if (cit != converterToAq_.end() && cit->second == aq) {
                converterToAq_.erase(cit);
            }
        }
        if (latestStartedAq_ == aq) latestStartedAq_ = nullptr;
        queues_.erase(it);
        RecomputePendingTrimFlagLocked();
    }

    void OnConverterDisposed(void* converter) noexcept {
        if (!converter) return;
        std::lock_guard lock(mutex_);
        auto cit = converterToAq_.find(converter);
        if (cit == converterToAq_.end()) return;
        void* aq = cit->second;
        converterToAq_.erase(cit);
        auto qit = queues_.find(aq);
        if (qit != queues_.end() && qit->second.converter == converter) {
            qit->second.converter = nullptr;
        }
    }

    void SetConverterMediaGeneration(void* converter, std::uint64_t generation) noexcept {
        if (!converter) return;
        std::lock_guard lock(mutex_);
        auto cit = converterToAq_.find(converter);
        if (cit == converterToAq_.end()) return;
        auto qit = queues_.find(cit->second);
        if (qit != queues_.end()) {
            qit->second.boundMediaGeneration = generation;
        }
    }

    void RecordHeardMediaSec(void* aq, double heardSec) noexcept {
        if (!aq) return;
        std::lock_guard lock(mutex_);
        auto qit = queues_.find(aq);
        if (qit != queues_.end() && heardSec >= 0.0) {
            qit->second.lastHeardMediaSec = heardSec;
        }
    }

    bool QueryConverterInfo(void* converter, AudioQueueConverterInfo& out) const noexcept {
        out = {};
        if (!converter) return false;
        std::lock_guard lock(mutex_);
        auto cit = converterToAq_.find(converter);
        if (cit == converterToAq_.end()) return false;
        auto qit = queues_.find(cit->second);
        if (qit == queues_.end()) return false;
        out.aq = qit->second.aq;
        out.state = qit->second.state;
        out.creationSeq = qit->second.creationSeq;
        out.startSeq = qit->second.startSeq;
        out.streamSampleRate = qit->second.streamSampleRate;
        return true;
    }

    bool QueryQueueMetadata(void* aq, std::uint64_t& outMediaGen, double& outStreamRate,
                            AudioQueueState& outState, std::int64_t& outStartQpc,
                            double& outLastHeardSec) const noexcept {
        outMediaGen = 0;
        outStreamRate = 0.0;
        outState = AudioQueueState::Unknown;
        outStartQpc = 0;
        outLastHeardSec = 0.0;
        if (!aq) return false;
        std::lock_guard lock(mutex_);
        auto qit = queues_.find(aq);
        if (qit == queues_.end()) return false;
        outMediaGen = qit->second.boundMediaGeneration;
        outStreamRate = qit->second.streamSampleRate;
        outState = qit->second.state;
        outStartQpc = qit->second.lastStartQpc;
        outLastHeardSec = qit->second.lastHeardMediaSec;
        return true;
    }

    std::uint64_t LatestStartSeq() const noexcept {
        return latestStartSeq_.load(std::memory_order_acquire);
    }

    // Returns true if converter belongs to an AudioQueue that is already Stopped/Disposed.
    bool IsConverterQueueStopped(void* converter) const noexcept {
        AudioQueueConverterInfo info{};
        if (!QueryConverterInfo(converter, info)) return false;
        return info.state == AudioQueueState::Stopped ||
               info.state == AudioQueueState::Disposed;
    }

    // Returns true if converter belongs to a Started AudioQueue.
    bool IsConverterQueueStarted(void* converter) const noexcept {
        AudioQueueConverterInfo info{};
        if (!QueryConverterInfo(converter, info)) return false;
        return info.state == AudioQueueState::Started;
    }

    // Returns true if `existing` belongs to a newer active/primed/started AudioQueue
    // than `incoming`, meaning `incoming` is a stale/transient old-decoder rebind
    // that must NOT evict `existing`.
    bool IsStaleRebindAttempt(void* existingConverter, void* incomingConverter) const noexcept {
        if (!existingConverter || !incomingConverter || existingConverter == incomingConverter) {
            return false;
        }
        std::lock_guard lock(mutex_);
        auto eit = converterToAq_.find(existingConverter);
        auto iit = converterToAq_.find(incomingConverter);
        if (eit == converterToAq_.end() || iit == converterToAq_.end()) return false;
        auto eq = queues_.find(eit->second);
        auto iq = queues_.find(iit->second);
        if (eq == queues_.end() || iq == queues_.end()) return false;

        const bool existingLive =
            eq->second.state == AudioQueueState::Created ||
            eq->second.state == AudioQueueState::Primed ||
            eq->second.state == AudioQueueState::Starting ||
            eq->second.state == AudioQueueState::Started;
        if (!existingLive) return false;

        // If incoming's AQ is older (created earlier) or already paused/stopped,
        // it must never evict a newer live AudioQueue.
        if (iq->second.state == AudioQueueState::Stopped ||
            iq->second.state == AudioQueueState::Disposed ||
            iq->second.state == AudioQueueState::Paused) {
            return true;
        }
        if (iq->second.creationSeq < eq->second.creationSeq) {
            return true;
        }
        return false;
    }

    // Consumes `rawFrames` decoded by `converter`, producing at most one contiguous
    // kept slice `[outSkipFront, outSkipFront + outEmitFrames)` (and if a single
    // decode call straddles a trimEnd + next buffer's trimStart, outputs up to 2
    // slices via `ConsumeTrimmedSlices`).
    struct Slice final {
        std::uint32_t offset{};
        std::uint32_t frames{};
    };

    std::size_t ConsumeTrimmedSlices(void* converter, std::uint32_t rawFrames,
                                     Slice (&outSlices)[4]) noexcept {
        if (rawFrames == 0) return 0;
        if (!hasPendingTrim_.load(std::memory_order_acquire) || !converter) {
            outSlices[0] = {0, rawFrames};
            return 1;
        }

        std::lock_guard lock(mutex_);
        auto cit = converterToAq_.find(converter);
        if (cit == converterToAq_.end()) {
            outSlices[0] = {0, rawFrames};
            return 1;
        }
        auto qit = queues_.find(cit->second);
        if (qit == queues_.end()) {
            outSlices[0] = {0, rawFrames};
            return 1;
        }
        auto& rec = qit->second;
        if (rec.trimQueue.empty() && rec.pendingSimpleTrimStart == 0) {
            outSlices[0] = {0, rawFrames};
            return 1;
        }

        std::size_t sliceCount = 0;
        std::uint32_t cursor = 0;
        std::uint32_t remaining = rawFrames;

        if (rec.pendingSimpleTrimStart > 0) {
            const auto skip = static_cast<std::uint32_t>(
                std::min<std::uint64_t>(rec.pendingSimpleTrimStart, remaining));
            rec.pendingSimpleTrimStart -= skip;
            cursor += skip;
            remaining -= skip;
        }

        while (remaining > 0 && !rec.trimQueue.empty()) {
            auto& front = rec.trimQueue.front();
            const std::uint64_t bufRem = front.rawFrames > front.consumedRaw
                ? (front.rawFrames - front.consumedRaw) : 0ull;
            if (bufRem == 0) {
                rec.trimQueue.pop_front();
                continue;
            }
            const auto take = static_cast<std::uint32_t>(
                std::min<std::uint64_t>(bufRem, remaining));
            const std::uint64_t segStart = front.consumedRaw;
            const std::uint64_t segEnd = segStart + take;
            const std::uint64_t keepStart = front.trimStart;
            const std::uint64_t keepEnd = front.rawFrames - front.trimEnd;

            const std::uint64_t lo = std::max(segStart, keepStart);
            const std::uint64_t hi = std::min(segEnd, keepEnd);
            if (hi > lo) {
                const auto off = static_cast<std::uint32_t>(cursor + (lo - segStart));
                const auto cnt = static_cast<std::uint32_t>(hi - lo);
                if (sliceCount > 0 &&
                    outSlices[sliceCount - 1].offset + outSlices[sliceCount - 1].frames == off) {
                    outSlices[sliceCount - 1].frames += cnt;
                } else if (sliceCount < 4) {
                    outSlices[sliceCount++] = {off, cnt};
                }
            }

            front.consumedRaw += take;
            cursor += take;
            remaining -= take;
            if (front.consumedRaw >= front.rawFrames) {
                rec.trimQueue.pop_front();
            }
        }

        // Any decoded frames beyond tracked trimQueue entries pass through untouched.
        if (remaining > 0) {
            if (sliceCount > 0 &&
                outSlices[sliceCount - 1].offset + outSlices[sliceCount - 1].frames == cursor) {
                outSlices[sliceCount - 1].frames += remaining;
            } else if (sliceCount < 4) {
                outSlices[sliceCount++] = {cursor, remaining};
            }
        }

        // Trim entries that have no remaining trimStart/trimEnd can be pruned
        // once all subsequent entries also have zero trims.
        while (!rec.trimQueue.empty() &&
               rec.trimQueue.front().trimStart == 0 &&
               rec.trimQueue.front().trimEnd == 0 &&
               !HasAnyNonZeroTrim(rec.trimQueue)) {
            rec.trimQueue.clear();
        }
        RecomputePendingTrimFlagLocked();
        return sliceCount;
    }

    void ClearAll() noexcept {
        std::lock_guard lock(mutex_);
        queues_.clear();
        converterToAq_.clear();
        latestStartedAq_ = nullptr;
        hasPendingTrim_.store(false, std::memory_order_release);
    }

private:
    static bool HasAnyNonZeroTrim(const std::deque<TrimBufferEntry>& q) noexcept {
        for (const auto& e : q) {
            if (e.trimStart != 0 || e.trimEnd != 0) return true;
        }
        return false;
    }

    void LinkConverterLocked(void* aq, void* converter) noexcept {
        auto it = queues_.find(aq);
        if (it == queues_.end()) return;
        it->second.converter = converter;
        converterToAq_[converter] = aq;
    }

    void RecomputePendingTrimFlagLocked() noexcept {
        bool any = false;
        for (const auto& kv : queues_) {
            if (kv.second.pendingSimpleTrimStart != 0 || !kv.second.trimQueue.empty()) {
                any = true;
                break;
            }
        }
        hasPendingTrim_.store(any, std::memory_order_release);
    }

    mutable std::mutex mutex_;
    std::unordered_map<void*, QueueRecord> queues_;
    std::unordered_map<void*, void*> converterToAq_;
    void* latestStartedAq_{};
    std::uint64_t nextCreationSeq_{};
    std::uint64_t nextStartSeq_{};
    std::atomic<std::uint64_t> latestStartSeq_{};
    std::atomic<bool> hasPendingTrim_{};
};

// ============================================================================
// Decoupled Read-Only Clock Synchronization Plane (AudioQueueClockSync)
// ============================================================================
// Projects physical WASAPI Exclusive DAC heard time H(t) onto CoreMedia via
// public CoreAudioToolbox APIs:
//   - AudioQueueGetProperty ('aqsr', 'qdtl')
//   - AudioQueueGetCurrentTime (startup anchor observation + warm-start align)
//   - AudioQueueDeviceGetCurrentTime (continuous closed-loop DAC tracking)
//
// Invariants:
//   1. Strictly READ-ONLY observer of WasapiClockFeed & AudioQueueLedger.
//   2. Strictly monotonic projected device sample time.
//   3. Hard per-step rate/step envelope (+/-1.0% and <=12ms per poll),
//      strictly inside CoreMedia's FigDerivedClock rate-sanity envelope
//      (~1.5%/s) and faqdcGetAnchorTime +/-100ms anomaly rejection filter.
//   4. Can be toggled off at any time with zero effect on audio data plane.
class AudioQueueClockSync final {
public:
    struct AudioTimeStampView final {
        double mSampleTime{};
        std::uint64_t mHostTime{};
        double mRateScalar{};
        std::uint64_t mFlags{};
    };

    AudioQueueClockSync(AudioQueueLedger& ledger, const WasapiClockFeed& clockFeed) noexcept
        : ledger_(ledger), clockFeed_(clockFeed) {}

    void SetEnabled(bool enabled) noexcept {
        enabled_.store(enabled, std::memory_order_release);
    }

    bool Enabled() const noexcept {
        return enabled_.load(std::memory_order_acquire);
    }

    void OnQueueCreated(void* aq) noexcept {
        if (!aq) return;
        std::lock_guard lock(mutex_);
        states_.erase(aq);
    }

    void OnQueueDisposed(void* aq) noexcept {
        if (!aq) return;
        std::lock_guard lock(mutex_);
        states_.erase(aq);
    }

    void OnQueueStarted(void* aq, std::int64_t nowQpc) noexcept {
        if (!aq) return;
        std::lock_guard lock(mutex_);
        auto& st = states_[aq];
        // Guard against duplicate call when both OnAudioQueueStarting and
        // OnAudioQueueStarted fire for the same AudioQueueStart invocation.
        if (st.awaitingStartupSync && st.lastStartQpc != 0 &&
            nowQpc >= st.lastStartQpc && (nowQpc - st.lastStartQpc) < 2'000'000) {
            return;
        }
        st.awaitingStartupSync = true;
        st.lastStartQpc = nowQpc;
        st.startupQdtlAdjusted = false;
        st.sinkLatencyMeasuredForStart = false;
        st.anchorDevInitialized = false;
        if (st.paused) {
            st.resumedFromPause = true;
            st.reseededForResume = false;
            st.paused = false;
            // On a short pause AUWASAPI keeps running continuously (do NOT
            // jump outSec back to origSec). On a long pause where AUWASAPI
            // tore down and reset to 0, OnDeviceGetCurrentTime detects the
            // reset (origSec < lastOrigSec or generation change) and re-seeds.
        } else {
            // Fresh queue start (cold start or prefetched gapless successor):
            // always re-seed from post-start AUWASAPI origSec.
            st.devInitialized = false;
        }
    }

    void OnQueuePaused(void* aq, std::int64_t nowQpc, std::int64_t qpcFreq) noexcept {
        if (!aq) return;
        WasapiClockSnapshot snap{};
        const bool haveSnap = clockFeed_.TryRead(snap);
        std::lock_guard lock(mutex_);
        auto it = states_.find(aq);
        if (it == states_.end()) return;
        auto& st = it->second;
        st.paused = true;
        if (haveSnap && st.matchedGeneration != 0 && snap.mediaGeneration == st.matchedGeneration) {
            double heard = 0.0;
            if (ComputeHeardSeconds(snap, nowQpc, heard)) {
                st.pausedHeardMediaSec = st.mediaOriginSec + heard;
                ledger_.RecordHeardMediaSec(aq, st.pausedHeardMediaSec);
            }
        }
        (void)qpcFreq;
    }

    // Hooked on public AudioQueueGetProperty after original call returns 0.
    // Observes 'aqsr' (device sample rate) and 'qdtl' (device latency frames).
    // During startup sync (immediately after AudioQueueStart), adjusts 'qdtl'
    // to match actual warm/cold WASAPI exclusive start latency so initial
    // startup offset is minimized right at CMTimebaseSetRateAndAnchorTime.
    void OnGetProperty(void* aq, std::uint32_t propId, void* outData,
                       const std::uint32_t* ioSize, std::int64_t nowQpc,
                       std::int64_t qpcFreq, std::uint32_t callerTid) noexcept {
        if (!aq || !outData || !ioSize) return;
        constexpr std::uint32_t kPropAqsr = 0x61717372u; // 'aqsr' (Float64)
        constexpr std::uint32_t kPropQdtl = 0x7164746Cu; // 'qdtl' (UInt32)

        if (propId == kPropAqsr && *ioSize >= sizeof(double)) {
            const double sr = *static_cast<const double*>(outData);
            if (sr >= 8000.0 && sr <= 768000.0) {
                std::lock_guard lock(mutex_);
                states_[aq].deviceSampleRate = sr;
            }
            return;
        }

        if (propId == kPropQdtl && *ioSize >= sizeof(std::uint32_t)) {
            auto* qdtlPtr = static_cast<std::uint32_t*>(outData);
            const std::uint32_t origFrames = *qdtlPtr;

            WasapiClockSnapshot snap{};
            const bool haveSnap = clockFeed_.TryRead(snap);
            std::uint64_t aqGen = 0;
            double streamRate = 0.0;
            AudioQueueState aqState = AudioQueueState::Unknown;
            std::int64_t aqStartQpc = 0;
            double lastHeard = 0.0;
            ledger_.QueryQueueMetadata(aq, aqGen, streamRate, aqState, aqStartQpc, lastHeard);

            std::lock_guard lock(mutex_);
            auto& st = states_[aq];
            if (st.deviceSampleRate <= 0.0) st.deviceSampleRate = 384000.0;

            const bool aqActive =
                aqState == AudioQueueState::Starting || aqState == AudioQueueState::Started;
            if (!enabled_.load(std::memory_order_acquire) || qpcFreq <= 0 || !aqActive) {
                st.reportedQdtlFrames = origFrames;
                return;
            }

            // CoreMedia's subaq_performStartupSync queries 'qdtl' BOTH right before
            // and right after AudioQueueGetCurrentTime on the same thread. Keep
            // both reads identical to the startup-adjusted latency value.
            if (!st.awaitingStartupSync) {
                if (st.startupQdtlAdjusted && st.anchorValid &&
                    st.lastQdtlTid == callerTid &&
                    nowQpc >= st.anchorHostQpc &&
                    (nowQpc - st.anchorHostQpc) < (qpcFreq / 4)) {
                    *qdtlPtr = st.reportedQdtlFrames;
                    return;
                }
                st.reportedQdtlFrames = origFrames;
                return;
            }

            st.lastQdtlTid = callerTid;
            st.lastQdtlQpc = nowQpc;

            // Compute desired initial qdtl for subaq_performStartupSync:
            //   - If WASAPI exclusive sink is ALREADY running for this generation
            //     (warm same-rate start / seek) OR preserved open on short-pause
            //     resume (resumes in < 1 ms), there is zero pending start lag:
            //     report qdtl = 0 (and OnGetCurrentTime aligns exact H).
            //   - If WASAPI sink is NOT yet running (cold start / rate switch),
            //     report our learned EMA cold-start latency (~95ms default),
            //     avoiding the +80..+120ms initial lyrics lead.
            std::uint32_t targetQdtl = origFrames;
            const bool sinkRunningForAq =
                haveSnap && snap.running &&
                aqGen != 0 && snap.mediaGeneration == aqGen &&
                snap.startQpc > 0 &&
                snap.startQpc >= st.lastStartQpc - (qpcFreq / 2);
            const bool shortPausePreservedForAq =
                st.resumedFromPause && haveSnap &&
                aqGen != 0 && snap.mediaGeneration == aqGen &&
                st.matchedGeneration == aqGen &&
                (snap.running || snap.paused);
            if (sinkRunningForAq || shortPausePreservedForAq) {
                targetQdtl = 0u;
            } else if (!st.resumedFromPause) {
                const double estSec = std::clamp(coldStartLatencyEmaSec_, 0.022, 0.200);
                targetQdtl = static_cast<std::uint32_t>(std::llround(estSec * st.deviceSampleRate));
            }
            *qdtlPtr = targetQdtl;
            st.reportedQdtlFrames = targetQdtl;
            st.startupQdtlAdjusted = true;
        }
    }

    // Hooked on public AudioQueueGetCurrentTime after original call returns 0.
    // Captures subaq_performStartupSync's exact anchor so AudioQueueDeviceGetCurrentTime
    // knows V_apple(t) to sub-millisecond accuracy.
    void OnGetCurrentTime(void* aq, AudioTimeStampView& ts, std::int64_t nowQpc,
                          std::int64_t qpcFreq, std::uint32_t callerTid) noexcept {
        if (!aq || qpcFreq <= 0) return;
        // Startup sync calls AudioQueueGetCurrentTime with SampleTime|HostTime (flags=3)
        // right after querying 'qdtl' on the same thread (within ~10ms).
        if ((ts.mFlags & 3u) != 3u) return;

        WasapiClockSnapshot snap{};
        const bool haveSnap = clockFeed_.TryRead(snap);
        std::uint64_t aqGen = 0;
        double streamRate = 0.0;
        AudioQueueState aqState = AudioQueueState::Unknown;
        std::int64_t aqStartQpc = 0;
        double lastHeard = 0.0;
        ledger_.QueryQueueMetadata(aq, aqGen, streamRate, aqState, aqStartQpc, lastHeard);
        if (streamRate <= 0.0) return;

        std::lock_guard lock(mutex_);
        auto& st = states_[aq];
        if (st.deviceSampleRate <= 0.0) st.deviceSampleRate = 384000.0;

        const bool isStartupSync =
            st.awaitingStartupSync &&
            ((st.lastQdtlTid == callerTid &&
              (nowQpc - st.lastQdtlQpc) < (qpcFreq / 4)) || // within 250ms of 'qdtl'
             ts.mSampleTime <= streamRate * 0.05);

        if (!isStartupSync) return;

        const bool sinkRunningForAq =
            enabled_.load(std::memory_order_acquire) && haveSnap && snap.running &&
            aqGen != 0 && snap.mediaGeneration == aqGen && snap.startQpc > 0 &&
            snap.startQpc >= st.lastStartQpc - (qpcFreq / 2);
        const bool shortPausePreservedForAq =
            enabled_.load(std::memory_order_acquire) && st.resumedFromPause && haveSnap &&
            aqGen != 0 && snap.mediaGeneration == aqGen &&
            st.matchedGeneration == aqGen &&
            (snap.running || snap.paused);

        double anchorMediaSec = ts.mSampleTime / streamRate;
        const double anchorLatencySec =
            static_cast<double>(st.reportedQdtlFrames) / st.deviceSampleRate;

        // Warm start: WASAPI is already running before startup sync! Align the
        // initial sample time directly to true heard DAC time H(hostTime) so
        // V - H == 0.00ms from millisecond zero. Guard heard <= 0.250s so a
        // fresh track start can never inherit a multi-second timestamp.
        if (sinkRunningForAq && !st.resumedFromPause) {
            double heard = 0.0;
            const std::int64_t hostQpc =
                ts.mHostTime != 0 ? static_cast<std::int64_t>(ts.mHostTime) : nowQpc;
            if (ComputeHeardSeconds(snap, hostQpc, heard) &&
                heard >= 0.0 && heard <= 0.250) {
                anchorMediaSec = heard;
                ts.mSampleTime = heard * streamRate;
            }
        } else if (shortPausePreservedForAq) {
            // Short pause resume: the exclusive WASAPI sink was preserved on
            // the same mediaGeneration (running or <1ms from StartExit). Align
            // subaq_performStartupSync directly to true heard DAC time at
            // nowQpc so CMTimebase resumes at 0.00ms residual instead of
            // inheriting any AudioQueue EndPause lag or crawling at 1%/s.
            double heard = 0.0;
            if (ComputeHeardSeconds(snap, nowQpc, heard)) {
                const double totalHeardSec = st.mediaOriginSec + heard;
                if (totalHeardSec >= 0.0 && std::fabs(totalHeardSec - anchorMediaSec) <= 5.0) {
                    anchorMediaSec = totalHeardSec;
                    ts.mSampleTime = totalHeardSec * streamRate;
                    ts.mHostTime = static_cast<std::uint64_t>(nowQpc);
                }
            }
        }

        st.awaitingStartupSync = false;
        st.anchorValid = true;
        st.anchorHostQpc = ts.mHostTime != 0 ? static_cast<std::int64_t>(ts.mHostTime) : nowQpc;
        st.anchorMediaSec = anchorMediaSec;
        st.anchorLatencySec = anchorLatencySec;
        st.anchorDevInitialized = false;
        if (!st.resumedFromPause) {
            st.mediaOriginSec = 0.0;
        }
    }

    // Hooked on public AudioQueueDeviceGetCurrentTime after original call returns 0.
    // Projects physical WASAPI DAC heard time H(t) onto CoreMedia's FigAudioQueueDeviceClock
    // while strictly obeying CoreMedia's +/-100ms anomaly rejection filter.
    void OnDeviceGetCurrentTime(void* aq, AudioTimeStampView& ts, std::int64_t nowQpc,
                                std::int64_t qpcFreq) noexcept {
        if (!aq || !enabled_.load(std::memory_order_acquire) || qpcFreq <= 0) return;

        WasapiClockSnapshot snap{};
        const bool haveSnap = clockFeed_.TryRead(snap);

        std::uint64_t aqGen = 0;
        double streamRate = 0.0;
        AudioQueueState aqState = AudioQueueState::Unknown;
        std::int64_t aqStartQpc = 0;
        double lastHeard = 0.0;
        ledger_.QueryQueueMetadata(aq, aqGen, streamRate, aqState, aqStartQpc, lastHeard);

        // Pass through untouched until this AudioQueue is Starting or Started.
        // Prefetched gapless successor queues poll AudioQueueDeviceGetCurrentTime
        // while the outgoing track is still playing; seeding state before Start
        // would carry the outgoing track's AUWASAPI counter across a device reset.
        if (aqState != AudioQueueState::Starting && aqState != AudioQueueState::Started) return;

        std::lock_guard lock(mutex_);
        auto& st = states_[aq];
        if (st.deviceSampleRate <= 0.0) st.deviceSampleRate = 384000.0;

        const std::int64_t hostQpc =
            ts.mHostTime != 0 ? static_cast<std::int64_t>(ts.mHostTime) : nowQpc;
        const double origSec = ts.mSampleTime / st.deviceSampleRate;

        // First observation after fresh AudioQueueStart, OR after a long pause
        // where AUWASAPI reset / WASAPI reopened with a new generation:
        // seed cleanly from origSec.
        const bool longPauseReopened =
            st.resumedFromPause && !st.reseededForResume &&
            ((origSec + 0.500 < st.lastOrigSec) ||
             (haveSnap && snap.mediaGeneration != 0 &&
              st.matchedGeneration != 0 && snap.mediaGeneration != st.matchedGeneration) ||
             (aqGen != 0 && st.matchedGeneration != 0 && aqGen != st.matchedGeneration));
        const bool origResetBeforeAnchor =
            st.devInitialized && !st.anchorValid && (origSec + 0.500 < st.lastOrigSec);
        if (!st.devInitialized || origResetBeforeAnchor || longPauseReopened) {
            st.devInitialized = true;
            if (longPauseReopened) st.reseededForResume = true;
            st.lastOrigSec = origSec;
            st.lastOutSec = origSec;
            st.lastOutQpc = hostQpc;
            if (st.anchorValid && !st.anchorDevInitialized) {
                // Anchor occurred slightly before first AQ_DEV_TIME; project anchor dev time
                // backwards at 1.0x so V_rel(t) matches CoreMedia's FigDerivedClock anchor.
                const double dtFromAnchor =
                    static_cast<double>(hostQpc - st.anchorHostQpc) / static_cast<double>(qpcFreq);
                st.anchorDevSec = origSec - dtFromAnchor;
                st.anchorDevInitialized = true;
            }
            return;
        }
        st.lastOrigSec = origSec;

        // Compute elapsed host time since last device-clock query.
        const double dt = std::max(
            0.0, static_cast<double>(hostQpc - st.lastOutQpc) / static_cast<double>(qpcFreq));
        const double nominalSec = st.lastOutSec + dt;

        // Latch anchorDevSec if startup sync happened between two AQ_DEV_TIME calls.
        if (st.anchorValid && !st.anchorDevInitialized) {
            const double dtFromAnchor =
                static_cast<double>(hostQpc - st.anchorHostQpc) / static_cast<double>(qpcFreq);
            st.anchorDevSec = nominalSec - dtFromAnchor;
            st.anchorDevInitialized = true;
        }

        // Check if WASAPI Exclusive sink is actively running for THIS AudioQueue.
        // Require strict aqGen != 0 && snap.mediaGeneration == aqGen so a
        // prefetched gapless successor queue never reads the outgoing track's clock.
        const bool sinkActiveForAq =
            haveSnap && snap.running && snap.mediaGeneration != 0 &&
            aqGen != 0 && snap.mediaGeneration == aqGen;

        double outSec = nominalSec;

        if (sinkActiveForAq && st.anchorValid && st.anchorDevInitialized) {
            // Detect sink reopen after long pause: RetireCaptureLocked flushed
            // the old PcmQueue, so the newly opened WASAPI generation starts
            // playing Apple's post-resume decode stream at st.anchorMediaSec
            // (not stale pausedHeardMediaSec from before the flush).
            if (st.resumedFromPause && snap.mediaGeneration != st.matchedGeneration) {
                st.mediaOriginSec = st.anchorMediaSec;
                st.resumedFromPause = false;
            } else if (st.resumedFromPause && snap.mediaGeneration == st.matchedGeneration) {
                // Short pause: sink was preserved with buffer; no origin offset needed.
                st.resumedFromPause = false;
            }
            st.matchedGeneration = snap.mediaGeneration;

            // Update cold-start latency EMA once per fresh AudioQueue start when
            // WASAPI started after startup sync (cold start / rate switch).
            if (!st.sinkLatencyMeasuredForStart && st.mediaOriginSec == 0.0 &&
                snap.startQpc > st.anchorHostQpc) {
                st.sinkLatencyMeasuredForStart = true;
                const double measured =
                    static_cast<double>(snap.startQpc - st.anchorHostQpc) /
                    static_cast<double>(qpcFreq);
                if (measured >= 0.020 && measured <= 0.300) {
                    coldStartLatencyEmaSec_ = 0.7 * coldStartLatencyEmaSec_ + 0.3 * measured;
                }
            }

            double heardSinkSec = 0.0;
            if (ComputeHeardSeconds(snap, hostQpc, heardSinkSec)) {
                const double totalHeardSec = st.mediaOriginSec + heardSinkSec;
                ledger_.RecordHeardMediaSec(aq, totalHeardSec);

                // CoreMedia's CMTimebase computes:
                //   V_rel(t) = (anchorMediaSec - anchorLatencySec) + (P(t) - anchorDevSec)
                // Solving V_rel(t) == totalHeardSec for P_target(t):
                const double targetSec =
                    st.anchorDevSec + totalHeardSec - (st.anchorMediaSec - st.anchorLatencySec);

                // Enforce hard safety envelope strictly inside CoreMedia's
                // FigDerivedClock rate-sanity envelope (~1.5%/s observed live)
                // and faqdcGetAnchorTime +/-100ms filter (1.0% * 10s = 100ms):
                //   |outSec - nominalSec| <= min(0.010 * dt, 0.012s)
                const double err = targetSec - nominalSec;
                const double maxStep = std::min(0.010 * dt, 0.012);
                const double correction = std::clamp(err, -maxStep, maxStep);
                outSec = std::max(st.lastOutSec, nominalSec + correction);
            }
        } else {
            // Sink not yet active (cold start opening) or paused: stay cleanly
            // at exact 1.0x monotonic host advance without tripping +/-100ms filter.
            outSec = std::max(st.lastOutSec, nominalSec);
        }

        st.lastOutSec = outSec;
        st.lastOutQpc = hostQpc;

        ts.mSampleTime = outSec * st.deviceSampleRate;
        ts.mHostTime = static_cast<std::uint64_t>(hostQpc);
        ts.mRateScalar = 1.0;
        ts.mFlags = 7u;
    }

    double ColdStartLatencyEmaSec() const noexcept {
        std::lock_guard lock(mutex_);
        return coldStartLatencyEmaSec_;
    }

private:
    struct QueueClockState final {
        double deviceSampleRate{384000.0};
        std::uint32_t reportedQdtlFrames{8448u};
        std::uint32_t lastQdtlTid{};
        std::int64_t lastQdtlQpc{};
        std::int64_t lastStartQpc{};
        bool awaitingStartupSync{};
        bool startupQdtlAdjusted{};
        bool sinkLatencyMeasuredForStart{};

        bool anchorValid{};
        std::int64_t anchorHostQpc{};
        double anchorMediaSec{};
        double anchorLatencySec{};
        bool anchorDevInitialized{};
        double anchorDevSec{};

        bool devInitialized{};
        double lastOrigSec{};
        double lastOutSec{};
        std::int64_t lastOutQpc{};

        bool paused{};
        bool resumedFromPause{};
        bool reseededForResume{};
        double pausedHeardMediaSec{};
        double mediaOriginSec{};
        std::uint64_t matchedGeneration{};
    };

    AudioQueueLedger& ledger_;
    const WasapiClockFeed& clockFeed_;
    std::atomic<bool> enabled_{true};
    mutable std::mutex mutex_;
    std::unordered_map<void*, QueueClockState> states_;
    double coldStartLatencyEmaSec_{0.100};
};

} // namespace ammod::audio_v2
