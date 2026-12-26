#include "LosslessQualityLock.h"
#include "LosslessQualityPolicy.h"
#include "ProcessLifetime.h"

#include <windows.h>

#include <MinHook.h>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace ammod::quality {
namespace {

// FigSimpleAlternateFilterCreate copies these five pointers, retains context,
// and serializes reset/visit/test per filter.
using ResetFn = void(__cdecl*)(void*);
using VisitFn = void(__cdecl*)(void*, void*, void*);
using PredicateFn = unsigned char(__cdecl*)(void*, void*, void*);
using CompareFn = std::int64_t(__cdecl*)(void*, void*, void*);
using DescriptionFn = void*(__cdecl*)(void*, void*);

struct Callbacks {
    ResetFn reset;
    VisitFn visit;
    PredicateFn accept;
    CompareFn fallbackCompare;
    DescriptionFn description;
};
static_assert(sizeof(Callbacks) == 40);

struct CFArrayCallBacks {
    std::int64_t version;
    const void*(__cdecl* retain)(void* allocator, const void* value);
    void(__cdecl* release)(void* allocator, const void* value);
    void*(__cdecl* copyDescription)(const void* value);
    unsigned char(__cdecl* equal)(const void* value1, const void* value2);
};

using SimpleFactoryFn = std::int32_t(__cdecl*)(void*, void*, std::uint32_t,
                                               const Callbacks*, void*, void**);
using TreeCreateFn = std::int32_t(__cdecl*)(void*, void**);
using TreeInsertLeafFn = std::int32_t(__cdecl*)(void*, void*, std::uint32_t);
using TreeSetFallbackFn = std::int32_t(__cdecl*)(void*, void*);
using TreeCreateFilterFn = std::int32_t(__cdecl*)(void*, void*, std::uint32_t, void**);

SimpleFactoryFn originalCreate{};
TreeCreateFilterFn originalSeal{};
TreeCreateFn treeCreate{};
TreeInsertLeafFn treeInsertLeaf{};
TreeSetFallbackFn treeSetFallback{};
SubtypeFactory allowableSubtypeCreate{};
double(__cdecl* maxSampleRate)(void*){};
void* allowableMediaSubtypesName{};

void*(__cdecl* arrayCreate)(void*, const void**, std::int64_t, const void*){};
const void*(__cdecl* arrayValue)(const void*, std::int64_t){};
std::int64_t(__cdecl* arrayCount)(const void*){};
void*(__cdecl* dataCreate)(void*, const void*, std::int64_t){};
const unsigned char*(__cdecl* dataBytes)(const void*){};
void(__cdecl* release)(const void*){};
const void*(__cdecl* retain)(const void*){};
void*(__cdecl* copyDescription)(const void*){};
unsigned char(__cdecl* cfEqual)(const void*, const void*){};
void*(__cdecl* stringCreateWithCString)(void*, const char*, std::uint32_t){};
const void* cfTypeArrayCallbacks{};
void* wrapperTagName{};

// Self-test-only exports (resolved during Install, not retained for hot path).
using AlternateCreateSerializedFn = std::int32_t(__cdecl*)(void*, void*, void*, void**);
using BossCreateFn = std::int32_t(__cdecl*)(void*, void**);
using BossAddFilterFn = std::int32_t(__cdecl*)(void*, void*);
using BossInitListFn = std::int32_t(__cdecl*)(void*, void*, void*, void*, void**);
using BossCopyPropFn = std::int32_t(__cdecl*)(void*, void*, void*, void**);

LogFunction writeLog{};
std::mutex installMutex;
bool installed{};
std::atomic<bool> imageRejected{};
std::atomic<bool> enabled{};
std::atomic<std::uint64_t> policyGeneration{1};

thread_local bool creatingStrictFilter{};
thread_local bool wrappedStrictFilter{};
thread_local std::uint16_t creatingStrictTier{};
thread_local bool wrappingTree{};
thread_local bool selfTesting{};
thread_local bool selfTestEnabled{};

std::atomic<std::int64_t> liveLeafStates{};
std::atomic<std::int64_t> liveWrapperStates{};

constexpr std::size_t kMaxThreadSlots = 64;

bool IsLockEnabled() noexcept {
    return selfTesting ? selfTestEnabled : enabled.load(std::memory_order_acquire);
}

template <typename Map>
void PruneOldestSlotIfFull(Map& slots) {
    if (slots.size() < kMaxThreadSlots) return;
    auto oldest = slots.begin();
    for (auto it = slots.begin(); it != slots.end(); ++it) {
        if (it->second.touchSeq < oldest->second.touchSeq) oldest = it;
    }
    if (oldest != slots.end()) slots.erase(oldest);
}

struct LeafEvalSlot {
    bool active{};
    bool primedByTree{};
    bool enabled{};
    bool sawLossless{};
    std::uint32_t bestRate{};
    std::uint64_t generation{};
    std::uint64_t touchSeq{};
};

struct LeafState {
    std::atomic<std::int32_t> refs{1};
    PredicateFn nativeAccept{};
    DescriptionFn nativeDescription{};
    void* nativeContext{};
    std::uint16_t tier{};
    std::mutex evalMutex;
    std::unordered_map<DWORD, LeafEvalSlot> slots;
    std::atomic<std::uint64_t> touchCounter{0};
    std::atomic<std::uint32_t> lastLoggedRate{0};

    LeafState(PredicateFn acceptFn, DescriptionFn descFn, void* nativeCtx, std::uint16_t qualityTier)
        : nativeAccept(acceptFn), nativeDescription(descFn),
          nativeContext(nativeCtx ? const_cast<void*>(retain(nativeCtx)) : nullptr),
          tier(qualityTier) {
        liveLeafStates.fetch_add(1, std::memory_order_acq_rel);
    }

    ~LeafState() {
        if (nativeContext) release(nativeContext);
        liveLeafStates.fetch_sub(1, std::memory_order_acq_rel);
    }

    void AddRef() noexcept {
        refs.fetch_add(1, std::memory_order_relaxed);
    }

    void Release() noexcept {
        if (refs.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            delete this;
        }
    }
};

struct LeafBinding {
    LeafState* state{};
    void* filter{};

    LeafBinding(LeafState* s, void* f)
        : state(s), filter(f ? const_cast<void*>(retain(f)) : nullptr) {
        if (state) state->AddRef();
    }

    LeafBinding(const LeafBinding& other)
        : state(other.state), filter(other.filter ? const_cast<void*>(retain(other.filter)) : nullptr) {
        if (state) state->AddRef();
    }

    LeafBinding(LeafBinding&& other) noexcept
        : state(other.state), filter(other.filter) {
        other.state = nullptr;
        other.filter = nullptr;
    }

    LeafBinding& operator=(const LeafBinding&) = delete;
    LeafBinding& operator=(LeafBinding&&) = delete;

    ~LeafBinding() {
        if (filter) release(filter);
        if (state) state->Release();
    }
};

struct WrapperLeafEval {
    bool sawLossless{};
    std::uint32_t bestRate{};
};

struct WrapperEvalSlot {
    bool enabled{};
    std::vector<WrapperLeafEval> perLeaf;
    std::uint64_t touchSeq{};
};

struct WrapperState {
    std::atomic<std::int32_t> refs{1};
    std::vector<LeafBinding> leaves;
    std::mutex evalMutex;
    std::unordered_map<DWORD, WrapperEvalSlot> slots;
    std::atomic<std::uint64_t> touchCounter{0};

    explicit WrapperState(std::vector<LeafBinding>&& boundLeaves)
        : leaves(std::move(boundLeaves)) {
        liveWrapperStates.fetch_add(1, std::memory_order_relaxed);
    }

    ~WrapperState() {
        liveWrapperStates.fetch_sub(1, std::memory_order_relaxed);
    }

    void AddRef() noexcept {
        refs.fetch_add(1, std::memory_order_relaxed);
    }

    void Release() noexcept {
        if (refs.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            delete this;
        }
    }
};

template <typename T>
T* LocateStateFromToken(const void* token) noexcept {
    if (!token) return nullptr;
    T* ptr{};
    std::memcpy(&ptr, dataBytes(token), sizeof(ptr));
    return ptr;
}

template <typename T>
const void* __cdecl RetainStateToken(void*, const void* token) {
    if (auto* state = LocateStateFromToken<T>(token)) state->AddRef();
    return token ? retain(token) : nullptr;
}

template <typename T>
void __cdecl ReleaseStateToken(void*, const void* token) {
    if (auto* state = LocateStateFromToken<T>(token)) state->Release();
    if (token) release(token);
}

template <typename T>
void* CreateStateContext(void* allocator, T* state) {
    static const CFArrayCallBacks callbacks{
        0, &RetainStateToken<T>, &ReleaseStateToken<T>, nullptr, nullptr};
    void* token = dataCreate(allocator, &state, static_cast<std::int64_t>(sizeof(state)));
    if (!token) return nullptr;
    const void* values[]{token};
    void* context = arrayCreate(allocator, values, 1, &callbacks);
    release(token);
    return context;
}

LeafState* GetLeafState(void* context) {
    return LocateStateFromToken<LeafState>(arrayValue(context, 0));
}

WrapperState* GetWrapperState(void* context) {
    return LocateStateFromToken<WrapperState>(arrayValue(context, 0));
}

void* __cdecl WrapperDescribe(void*, void*) {
    return wrapperTagName ? const_cast<void*>(retain(wrapperTagName)) : nullptr;
}

struct StrictProbe {
    std::vector<LeafBinding> leaves;

    void Record(LeafState* state, void* filter) {
        if (!state || !filter) return;
        for (const auto& existing : leaves) {
            if (existing.state == state) return;
        }
        leaves.emplace_back(state, filter);
    }
};

thread_local StrictProbe* activeProbe{};

void __cdecl LeafReset(void* context) {
    if (ammod::ProcessExiting()) return;
    auto& state = *GetLeafState(context);
    const DWORD tid = GetCurrentThreadId();
    const auto currentGen = policyGeneration.load(std::memory_order_acquire);
    const bool isEnabled = IsLockEnabled();
    std::lock_guard lock(state.evalMutex);
    auto it = state.slots.find(tid);
    if (it != state.slots.end() && it->second.primedByTree &&
        it->second.generation == currentGen) {
        // The enclosing wrapped tree already primed this thread's slot with the
        // full pre-filter candidate inventory; preserve that ceiling across
        // nested simple-filter resets and fallback re-evaluations.
        return;
    }
    if (it == state.slots.end()) {
        PruneOldestSlotIfFull(state.slots);
        it = state.slots.emplace(tid, LeafEvalSlot{}).first;
    }
    auto& slot = it->second;
    if (!slot.active || slot.generation != currentGen) {
        slot.active = true;
        slot.primedByTree = false;
        slot.sawLossless = false;
        slot.bestRate = 0;
        slot.generation = currentGen;
    }
    slot.enabled = isEnabled;
    slot.touchSeq = state.touchCounter.fetch_add(1, std::memory_order_relaxed) + 1;
}

void __cdecl LeafObserve(void* alternate, void* context, void* filter) {
    if (ammod::ProcessExiting()) return;
    auto& state = *GetLeafState(context);
    const DWORD tid = GetCurrentThreadId();
    {
        std::lock_guard lock(state.evalMutex);
        const auto it = state.slots.find(tid);
        if (it == state.slots.end() || !it->second.enabled) return;
    }
    const bool allowed = state.nativeAccept(alternate, state.nativeContext, filter) != 0;
    if (!allowed) return;
    std::uint32_t candidateRate{};
    if (state.tier == 20) {
        Selection candidate{192000, 0};
        candidate.Observe(true, maxSampleRate(alternate));
        candidateRate = candidate.bestRate;
    }
    bool raisedRate{};
    std::uint32_t newBestRate{};
    {
        std::lock_guard lock(state.evalMutex);
        const auto it = state.slots.find(tid);
        if (it == state.slots.end() || !it->second.enabled) return;
        it->second.sawLossless = true;
        if (state.tier == 20 && candidateRate > it->second.bestRate) {
            it->second.bestRate = candidateRate;
            raisedRate = true;
            newBestRate = candidateRate;
        }
    }
    if (raisedRate && !selfTesting && writeLog &&
        state.lastLoggedRate.exchange(newBestRate, std::memory_order_relaxed) != newBestRate) {
        writeLog(L"Strict ALAC quality filter=" +
                 std::to_wstring(reinterpret_cast<std::uintptr_t>(filter)) +
                 L" highestAvailableRate=" + std::to_wstring(newBestRate) +
                 L" ceiling=192000; bandwidth downgrade forbidden");
    }
}

unsigned char __cdecl LeafAccept(void* alternate, void* context, void* filter) {
    if (ammod::ProcessExiting()) return 1;
    auto& state = *GetLeafState(context);
    const DWORD tid = GetCurrentThreadId();
    LeafEvalSlot slot{};
    {
        std::lock_guard lock(state.evalMutex);
        const auto it = state.slots.find(tid);
        if (it == state.slots.end()) return 1;
        slot = it->second;
    }
    if (!slot.enabled) return 1;
    if (!slot.sawLossless) return 1;
    const bool allowed = state.nativeAccept(alternate, state.nativeContext, filter) != 0;
    if (!allowed) return 0;
    if (state.tier == 15) return 1;
    const Selection selection{192000, slot.bestRate};
    return static_cast<unsigned char>(selection.Accept(true, maxSampleRate(alternate)));
}

void* __cdecl LeafDescribe(void* filter, void* context) {
    if (ammod::ProcessExiting()) return nullptr;
    auto* state = GetLeafState(context);
    if (activeProbe) activeProbe->Record(state, filter);
    return state->nativeDescription
        ? state->nativeDescription(filter, state->nativeContext)
        : nullptr;
}

void __cdecl WrapperPreReset(void* context) {
    if (ammod::ProcessExiting()) return;
    auto& wrapper = *GetWrapperState(context);
    const DWORD tid = GetCurrentThreadId();
    const bool isEnabled = IsLockEnabled();
    const auto currentGen = policyGeneration.load(std::memory_order_acquire);
    {
        std::lock_guard lock(wrapper.evalMutex);
        auto it = wrapper.slots.find(tid);
        if (it == wrapper.slots.end()) {
            PruneOldestSlotIfFull(wrapper.slots);
            it = wrapper.slots.emplace(tid, WrapperEvalSlot{}).first;
        }
        auto& slot = it->second;
        slot.enabled = isEnabled;
        slot.perLeaf.assign(wrapper.leaves.size(), WrapperLeafEval{});
        slot.touchSeq = wrapper.touchCounter.fetch_add(1, std::memory_order_relaxed) + 1;
    }
    for (const auto& leaf : wrapper.leaves) {
        auto& state = *leaf.state;
        std::lock_guard lock(state.evalMutex);
        auto it = state.slots.find(tid);
        if (it == state.slots.end()) {
            PruneOldestSlotIfFull(state.slots);
            it = state.slots.emplace(tid, LeafEvalSlot{}).first;
        }
        auto& slot = it->second;
        slot.active = true;
        slot.primedByTree = true;
        slot.enabled = isEnabled;
        slot.sawLossless = false;
        slot.bestRate = 0;
        slot.generation = currentGen;
        slot.touchSeq = state.touchCounter.fetch_add(1, std::memory_order_relaxed) + 1;
    }
}

void __cdecl WrapperPreObserve(void* alternate, void* context, void*) {
    if (ammod::ProcessExiting()) return;
    auto& wrapper = *GetWrapperState(context);
    const DWORD tid = GetCurrentThreadId();
    {
        std::lock_guard lock(wrapper.evalMutex);
        const auto it = wrapper.slots.find(tid);
        if (it == wrapper.slots.end() || !it->second.enabled) return;
    }
    for (std::size_t i = 0; i < wrapper.leaves.size(); ++i) {
        const auto& leaf = wrapper.leaves[i];
        auto& state = *leaf.state;
        const bool allowed = state.nativeAccept(alternate, state.nativeContext, leaf.filter) != 0;
        if (!allowed) continue;
        std::uint32_t candidateRate{};
        if (state.tier == 20) {
            Selection candidate{192000, 0};
            candidate.Observe(true, maxSampleRate(alternate));
            candidateRate = candidate.bestRate;
        }
        {
            std::lock_guard lock(wrapper.evalMutex);
            const auto it = wrapper.slots.find(tid);
            if (it != wrapper.slots.end() && it->second.enabled && i < it->second.perLeaf.size()) {
                it->second.perLeaf[i].sawLossless = true;
                if (state.tier == 20 && candidateRate > it->second.perLeaf[i].bestRate) {
                    it->second.perLeaf[i].bestRate = candidateRate;
                }
            }
        }
        bool raisedRate{};
        std::uint32_t newBestRate{};
        {
            std::lock_guard lock(state.evalMutex);
            const auto it = state.slots.find(tid);
            if (it != state.slots.end() && it->second.enabled) {
                it->second.sawLossless = true;
                if (state.tier == 20 && candidateRate > it->second.bestRate) {
                    it->second.bestRate = candidateRate;
                    raisedRate = true;
                    newBestRate = candidateRate;
                }
            }
        }
        if (raisedRate && !selfTesting && writeLog &&
            state.lastLoggedRate.exchange(newBestRate, std::memory_order_relaxed) != newBestRate) {
            writeLog(L"Strict ALAC quality filter=" +
                     std::to_wstring(reinterpret_cast<std::uintptr_t>(leaf.filter)) +
                     L" highestAvailableRate=" + std::to_wstring(newBestRate) +
                     L" ceiling=192000; bandwidth downgrade forbidden");
        }
    }
}

unsigned char __cdecl WrapperPreAccept(void*, void*, void*) {
    return 1;
}

unsigned char __cdecl WrapperPostAccept(void* alternate, void* context, void*) {
    if (ammod::ProcessExiting()) return 1;
    auto& wrapper = *GetWrapperState(context);
    const DWORD tid = GetCurrentThreadId();
    WrapperEvalSlot eval{};
    {
        std::lock_guard lock(wrapper.evalMutex);
        const auto it = wrapper.slots.find(tid);
        if (it == wrapper.slots.end()) return 1;
        eval = it->second;
    }
    if (!eval.enabled) return 1;
    for (std::size_t i = 0; i < wrapper.leaves.size() && i < eval.perLeaf.size(); ++i) {
        const auto& leaf = wrapper.leaves[i];
        const auto& snap = eval.perLeaf[i];
        if (!snap.sawLossless) continue;
        const bool allowed = leaf.state->nativeAccept(alternate, leaf.state->nativeContext, leaf.filter) != 0;
        if (!allowed) {
            if (!selfTesting && writeLog) {
                writeLog(L"Strict ALAC tree rejected non-lossless fallback candidate filter=" +
                         std::to_wstring(reinterpret_cast<std::uintptr_t>(leaf.filter)));
            }
            return 0;
        }
        if (leaf.state->tier == 15) continue;
        const Selection selection{192000, snap.bestRate};
        if (!selection.Accept(true, maxSampleRate(alternate))) {
            if (!selfTesting && writeLog) {
                writeLog(L"Strict ALAC tree rejected bandwidth/fallback downgrade filter=" +
                         std::to_wstring(reinterpret_cast<std::uintptr_t>(leaf.filter)) +
                         L" requiredRate=" + std::to_wstring(snap.bestRate));
            }
            return 0;
        }
    }
    return 1;
}

bool MatchesAllowableSubtypesName(void* name) noexcept {
    if (!name || !allowableMediaSubtypesName) return false;
    return name == allowableMediaSubtypesName || cfEqual(name, allowableMediaSubtypesName) != 0;
}

std::int32_t __cdecl HookSimpleCreate(void* allocator, void* name, std::uint32_t priority,
                                      const Callbacks* callbacks, void* context, void** output) {
    if (ammod::ProcessExiting() || !creatingStrictFilter) {
        return originalCreate(allocator, name, priority, callbacks, context, output);
    }
    if (output) *output = nullptr;
    // Validate callback shape and exported filter name synchronously inside
    // FigAlternateAllowableMediaSubtypeFilterCreate; never hardcode Apple's
    // internal constructor priority constant.
    if (!output || !context || !callbacks ||
        !MatchesAllowableSubtypesName(name) ||
        callbacks->reset || callbacks->visit || !callbacks->accept || callbacks->fallbackCompare) {
        return -1;
    }
    if (creatingStrictTier != 15 && creatingStrictTier != 20) return -1;
    // Consume the one-shot capture flag so unexpected nested calls cannot attach twice.
    creatingStrictFilter = false;
    auto* state = new (std::nothrow) LeafState(
        callbacks->accept, callbacks->description, context, creatingStrictTier);
    if (!state) return -1;
    void* retained = CreateStateContext(allocator, state);
    state->Release();
    if (!retained) return -1;
    const Callbacks strict{LeafReset, LeafObserve, LeafAccept, nullptr, LeafDescribe};
    const auto result = originalCreate(allocator, name, priority, &strict, retained, output);
    release(retained);
    wrappedStrictFilter = result == 0 && *output;
    return result;
}

std::int32_t WrapTreeWithStrictGuard(void* name, std::uint32_t priority,
                                     void** outFilter, std::vector<LeafBinding>&& leaves) {
    void* originalFilter = *outFilter;
    auto* wrapper = new (std::nothrow) WrapperState(std::move(leaves));
    if (!wrapper) {
        release(originalFilter);
        *outFilter = nullptr;
        return -1;
    }
    void* context = CreateStateContext(nullptr, wrapper);
    wrapper->Release();
    if (!context) {
        release(originalFilter);
        *outFilter = nullptr;
        return -1;
    }
    void* pre{};
    void* post{};
    void* builder{};
    const Callbacks preCallbacks{WrapperPreReset, WrapperPreObserve, WrapperPreAccept, nullptr, WrapperDescribe};
    const Callbacks postCallbacks{nullptr, nullptr, WrapperPostAccept, nullptr, WrapperDescribe};
    // Priorities 3/2/1 order only our private 3-step wrapper tree (pre -> original -> post).
    // The sealed outer filter preserves Apple's exact name and priority.
    std::int32_t rc = originalCreate(nullptr, wrapperTagName, 3, &preCallbacks, context, &pre);
    if (rc == 0 && pre) {
        rc = originalCreate(nullptr, wrapperTagName, 1, &postCallbacks, context, &post);
    }
    if (rc == 0 && pre && post) {
        rc = treeCreate(nullptr, &builder);
    }
    if (rc == 0 && builder) {
        rc = treeInsertLeaf(builder, pre, 3);
        if (rc == 0) rc = treeInsertLeaf(builder, originalFilter, 2);
        if (rc == 0) rc = treeInsertLeaf(builder, post, 1);
    }
    void* wrapped{};
    if (rc == 0 && builder) {
        struct WrappingScope {
            bool prev;
            WrappingScope() : prev(wrappingTree) { wrappingTree = true; }
            ~WrappingScope() { wrappingTree = prev; }
        } scope;
        rc = originalSeal(builder, name, priority, &wrapped);
    }
    if (builder) release(builder);
    if (post) release(post);
    if (pre) release(pre);
    release(context);
    if (rc != 0 || !wrapped) {
        if (wrapped) release(wrapped);
        release(originalFilter);
        *outFilter = nullptr;
        return rc != 0 ? rc : -1;
    }
    release(originalFilter);
    *outFilter = wrapped;
    return 0;
}

std::int32_t __cdecl HookTreeSeal(void* builder, void* name, std::uint32_t priority, void** output) {
    const auto rc = originalSeal(builder, name, priority, output);
    if (rc != 0 || !output || !*output) return rc;
    if (ammod::ProcessExiting() || wrappingTree) return rc;
    if (!selfTesting && liveLeafStates.load(std::memory_order_acquire) <= 0) return rc;

    StrictProbe probe;
    StrictProbe* previous = activeProbe;
    activeProbe = &probe;
    void* description = copyDescription(*output);
    activeProbe = previous;
    if (description) release(description);

    if (probe.leaves.empty()) return rc;
    return WrapTreeWithStrictGuard(name, priority, output, std::move(probe.leaves));
}

// Install-time behavioral self-test: proves on the live CoreMedia image that
// CFCopyDescription synchronously visits normal and fallback branches, that
// strict wrapping prevents bandwidth/fallback downgrade, that same-level cap +
// fallback recovers high-rate ALAC, that AAC-only items remain playable, and
// that all self-test contexts release cleanly.
bool RunBehavioralSelfTest(HMODULE media, HMODULE foundation, TreeCreateFilterFn hookedSeal) {
    auto makeDict = reinterpret_cast<void*(__cdecl*)(void*, std::int64_t, const void*, const void*)>(
        GetProcAddress(foundation, "CFDictionaryCreateMutable"));
    auto dictSet = reinterpret_cast<void(__cdecl*)(void*, const void*, const void*)>(
        GetProcAddress(foundation, "CFDictionarySetValue"));
    auto dictKeyCb = GetProcAddress(foundation, "kCFTypeDictionaryKeyCallBacks");
    auto dictValCb = GetProcAddress(foundation, "kCFTypeDictionaryValueCallBacks");
    auto cfNumberCreate = reinterpret_cast<void*(__cdecl*)(void*, int, const void*)>(
        GetProcAddress(foundation, "CFNumberCreate"));
    auto cfUrlCreate = reinterpret_cast<void*(__cdecl*)(void*, void*, void*)>(
        GetProcAddress(foundation, "CFURLCreateWithString"));
    auto makeAltSerialized = reinterpret_cast<AlternateCreateSerializedFn>(
        GetProcAddress(media, "FigAlternateCreateWithSerializedRepresentation"));
    auto bossCreate = reinterpret_cast<BossCreateFn>(
        GetProcAddress(media, "FigAlternateSelectionBossCreate"));
    auto bossAddFilter = reinterpret_cast<BossAddFilterFn>(
        GetProcAddress(media, "FigAlternateSelectionBossAddFilter"));
    auto bossInit = reinterpret_cast<BossInitListFn>(
        GetProcAddress(media, "FigAlternateSelectionBossInitializeAlternateList"));
    auto bossCopyProp = reinterpret_cast<BossCopyPropFn>(
        GetProcAddress(media, "FigAlternateSelectionBossCopyProperty"));
    auto filteredPropExport = reinterpret_cast<void**>(
        GetProcAddress(media, "kFigAlternateSelectionBossProperty_FilteredAlternateList"));
    if (!makeDict || !dictSet || !dictKeyCb || !dictValCb || !cfNumberCreate || !cfUrlCreate ||
        !makeAltSerialized || !bossCreate || !bossAddFilter || !bossInit || !bossCopyProp ||
        !filteredPropExport || !*filteredPropExport) {
        return false;
    }
    void* filteredListProp = *filteredPropExport;
    constexpr std::uint32_t kUtf8 = 0x08000100;
    auto makeStr = [&](const char* text) {
        return stringCreateWithCString(nullptr, text, kUtf8);
    };
    auto makeNum = [&](std::int32_t value) {
        return cfNumberCreate(nullptr, 3 /*kCFNumberSInt32Type*/, &value);
    };
    auto makeAlt = [&](int index, const char* codec, std::int32_t sr) -> void* {
        void* d = makeDict(nullptr, 0, dictKeyCb, dictValCb);
        void* map = makeDict(nullptr, 0, dictKeyCb, dictValCb);
        void* loc = makeDict(nullptr, 0, dictKeyCb, dictValCb);
        if (!d || !map || !loc) {
            if (loc) release(loc);
            if (map) release(map);
            if (d) release(d);
            return nullptr;
        }
        auto addEntry = [&](void* target, const char* key, void* val) {
            void* k = makeStr(key);
            if (k && val) dictSet(target, k, val);
            if (k) release(k);
            if (val) release(val);
        };
        char uri[96]{};
        std::snprintf(uri, sizeof(uri), "file:///selftest/%d.m3u8", index);
        void* u = makeStr(uri);
        void* url = u ? cfUrlCreate(nullptr, u, nullptr) : nullptr;
        if (u) release(u);
        addEntry(loc, "FBPAEGLMK_SampleRate", makeNum(sr));
        addEntry(loc, "FBPAEGLMK_BitDepth", makeNum(24));
        addEntry(loc, "FBPAEGLMK_Channels", makeStr("2"));
        addEntry(loc, "FBPAEGLMK_Name", makeStr("stereo"));
        if (url) dictSet(map, url, loc);
        release(loc);
        addEntry(d, "FBPAEK_AudioGroupLocatorMap", map);
        addEntry(d, "FPAK_URL", url);
        addEntry(d, "FBPAEK_AudioGroupID", makeStr(codec));
        addEntry(d, "FBPAEK_CodecString", makeStr(codec));
        addEntry(d, "FBPAEK_DeclaredPeakBitRate", makeNum(256000 * (index + 1)));
        addEntry(d, "FBPAEK_AverageBitRate", makeNum(250000 * (index + 1)));
        addEntry(d, "FBPAEK_AlternateIndex", makeNum(index + 1));
        addEntry(d, "FBPAEK_ZeroIndexedAlternateIndex", makeNum(index));
        void* alt{};
        const auto rc = makeAltSerialized(nullptr, d, nullptr, &alt);
        release(d);
        return rc == 0 ? alt : nullptr;
    };

    auto evalFilter = [&](void* filter, void* inputList, std::int64_t& outCount,
                          double& firstRate) -> bool {
        outCount = -1;
        firstRate = 0.0;
        void* boss{};
        if (bossCreate(nullptr, &boss) != 0 || !boss) return false;
        bool ok = bossAddFilter(boss, filter) == 0 &&
                  bossInit(boss, inputList, nullptr, nullptr, nullptr) == 0;
        void* outList{};
        if (ok && bossCopyProp(boss, filteredListProp, nullptr, &outList) == 0 && outList) {
            outCount = arrayCount(outList);
            if (outCount > 0) {
                firstRate = maxSampleRate(const_cast<void*>(arrayValue(outList, 0)));
            }
            release(outList);
        } else {
            ok = false;
        }
        release(boss);
        return ok;
    };

    auto capAccept48 = +[](void* alt, void*, void*) -> unsigned char {
        return maxSampleRate(alt) <= 48000.0 ? 1 : 0;
    };
    auto rejectAll = +[](void*, void*, void*) -> unsigned char {
        return 0;
    };
    auto makeCapFilter = [&](PredicateFn pred) -> void* {
        const Callbacks cb{nullptr, nullptr, pred, nullptr, nullptr};
        void* f{};
        return originalCreate(nullptr, wrapperTagName, 100, &cb, nullptr, &f) == 0 ? f : nullptr;
    };

    struct SelfTestScope {
        SelfTestScope() {
            selfTesting = true;
            selfTestEnabled = true;
        }
        ~SelfTestScope() {
            selfTesting = false;
            selfTestEnabled = false;
            creatingStrictFilter = false;
            wrappedStrictFilter = false;
            creatingStrictTier = 0;
        }
    } scope;

    const auto leafBefore = liveLeafStates.load(std::memory_order_relaxed);
    const auto wrapperBefore = liveWrapperStates.load(std::memory_order_relaxed);

    void* aac = makeAlt(0, "mp4a.40.2", 48000);
    void* alac48 = makeAlt(1, "alac", 48000);
    void* alac96 = makeAlt(2, "alac", 96000);
    const void* mixedItems[]{aac, alac48, alac96};
    const void* aacItems[]{aac};
    void* mixedList = (aac && alac48 && alac96) ? arrayCreate(nullptr, mixedItems, 3, cfTypeArrayCallbacks) : nullptr;
    void* aacOnlyList = aac ? arrayCreate(nullptr, aacItems, 1, cfTypeArrayCallbacks) : nullptr;

    void* alacNum = makeNum(0x616C6163);
    void* qlacNum = makeNum(0x716C6163);
    const void* allowedItems[]{alacNum, qlacNum};
    void* allowed = (alacNum && qlacNum) ? arrayCreate(nullptr, allowedItems, 2, cfTypeArrayCallbacks) : nullptr;
    if (alacNum) release(alacNum);
    if (qlacNum) release(qlacNum);

    auto makeStrictLeaf = [&]() -> void* {
        void* leaf{};
        creatingStrictFilter = true;
        wrappedStrictFilter = false;
        creatingStrictTier = 20;
        const auto rc = allowableSubtypeCreate(nullptr, allowed, nullptr, &leaf);
        const bool ok = rc == 0 && wrappedStrictFilter && leaf != nullptr;
        creatingStrictFilter = false;
        wrappedStrictFilter = false;
        creatingStrictTier = 0;
        if (!ok && leaf) { release(leaf); leaf = nullptr; }
        return leaf;
    };

    bool passed = mixedList != nullptr && aacOnlyList != nullptr && allowed != nullptr;

    // Case 1: Normal tree with cap-48k + strict leaf -> rejects 48k downgrade (0 results),
    // preserves AAC-only input (1 result), and passes through when disabled (48k survives).
    if (passed) {
        void* leaf = makeStrictLeaf();
        void* cap48 = makeCapFilter(capAccept48);
        void* b{};
        void* tree{};
        passed = leaf && cap48 &&
                 treeCreate(nullptr, &b) == 0 &&
                 treeInsertLeaf(b, cap48, 2) == 0 &&
                 treeInsertLeaf(b, leaf, 1) == 0 &&
                 hookedSeal(b, wrapperTagName, 10, &tree) == 0 && tree != nullptr;
        if (passed) {
            std::int64_t count{};
            double rate{};
            passed = evalFilter(tree, mixedList, count, rate) && count == 0;
            if (passed) passed = evalFilter(tree, aacOnlyList, count, rate) && count == 1;
            if (passed) {
                selfTestEnabled = false;
                passed = evalFilter(tree, mixedList, count, rate) && count >= 1 && rate <= 48000.0;
                selfTestEnabled = true;
            }
        }
        if (tree) release(tree);
        if (b) release(b);
        if (cap48) release(cap48);
        if (leaf) release(leaf);
    }

    // Case 2: Hidden fallback-branch strict leaf -> CFCopyDescription must discover
    // strict leaf inside fallback branch and wrap outer tree.
    if (passed) {
        void* leaf = makeStrictLeaf();
        void* cap48 = makeCapFilter(capAccept48);
        void* reject = makeCapFilter(rejectAll);
        void* innerB{};
        void* innerTree{};
        void* outerB{};
        void* outerTree{};
        passed = leaf && cap48 && reject &&
                 treeCreate(nullptr, &innerB) == 0 &&
                 treeInsertLeaf(innerB, cap48, 2) == 0 &&
                 treeInsertLeaf(innerB, leaf, 1) == 0 &&
                 hookedSeal(innerB, wrapperTagName, 10, &innerTree) == 0 && innerTree &&
                 treeCreate(nullptr, &outerB) == 0 &&
                 treeInsertLeaf(outerB, reject, 1) == 0 &&
                 treeSetFallback(outerB, innerTree) == 0 &&
                 hookedSeal(outerB, wrapperTagName, 10, &outerTree) == 0 && outerTree;
        if (passed) {
            std::int64_t count{};
            double rate{};
            passed = evalFilter(outerTree, mixedList, count, rate) && count == 0;
        }
        if (outerTree) release(outerTree);
        if (outerB) release(outerB);
        if (innerTree) release(innerTree);
        if (innerB) release(innerB);
        if (reject) release(reject);
        if (cap48) release(cap48);
        if (leaf) release(leaf);
    }

    // Case 3: Same-level cap-48k + strict leaf with fallback branch carrying un-capped
    // strict leaf -> pre-priming causes main branch to reject 48k so fallback runs and
    // returns 96 kHz ALAC.
    if (passed) {
        void* leafMain = makeStrictLeaf();
        void* leafFallback = makeStrictLeaf();
        void* cap48 = makeCapFilter(capAccept48);
        void* b{};
        void* tree{};
        passed = leafMain && leafFallback && cap48 &&
                 treeCreate(nullptr, &b) == 0 &&
                 treeInsertLeaf(b, cap48, 2) == 0 &&
                 treeInsertLeaf(b, leafMain, 1) == 0 &&
                 treeSetFallback(b, leafFallback) == 0 &&
                 hookedSeal(b, wrapperTagName, 10, &tree) == 0 && tree != nullptr;
        if (passed) {
            std::int64_t count{};
            double rate{};
            passed = evalFilter(tree, mixedList, count, rate) && count == 1 && rate == 96000.0;
        }
        if (tree) release(tree);
        if (b) release(b);
        if (cap48) release(cap48);
        if (leafFallback) release(leafFallback);
        if (leafMain) release(leafMain);
    }

    if (allowed) release(allowed);
    if (aacOnlyList) release(aacOnlyList);
    if (mixedList) release(mixedList);
    if (alac96) release(alac96);
    if (alac48) release(alac48);
    if (aac) release(aac);

    // Ensure every self-test state object was destroyed when CF objects released.
    if (liveLeafStates.load(std::memory_order_relaxed) != leafBefore ||
        liveWrapperStates.load(std::memory_order_relaxed) != wrapperBefore) {
        passed = false;
    }
    return passed;
}

} // namespace

bool Unavailable() noexcept {
    return imageRejected.load(std::memory_order_acquire);
}

bool Install(HMODULE media, HMODULE foundation, LogFunction log) {
    std::lock_guard lock(installMutex);
    if (installed) return true;
    if (imageRejected.load(std::memory_order_acquire)) return false;
    writeLog = log;
    if (!media || !foundation) return false;

    maxSampleRate = reinterpret_cast<decltype(maxSampleRate)>(
        GetProcAddress(media, "FigAlternateGetMaxAudioSampleRate"));
    treeCreate = reinterpret_cast<TreeCreateFn>(
        GetProcAddress(media, "FigAlternateFilterTreeCreate"));
    treeInsertLeaf = reinterpret_cast<TreeInsertLeafFn>(
        GetProcAddress(media, "FigAlternateFilterTreeInsertLeaf"));
    treeSetFallback = reinterpret_cast<TreeSetFallbackFn>(
        GetProcAddress(media, "FigAlternateFilterTreeSetFallbackBranch"));
    allowableSubtypeCreate = reinterpret_cast<SubtypeFactory>(
        GetProcAddress(media, "FigAlternateAllowableMediaSubtypeFilterCreate"));
    auto* allowableNameExport = reinterpret_cast<void**>(
        GetProcAddress(media, "kFigAlternateFilterName_AllowableMediaSubtypes"));
    allowableMediaSubtypesName = allowableNameExport ? *allowableNameExport : nullptr;

    arrayCreate = reinterpret_cast<decltype(arrayCreate)>(
        GetProcAddress(foundation, "CFArrayCreate"));
    arrayValue = reinterpret_cast<decltype(arrayValue)>(
        GetProcAddress(foundation, "CFArrayGetValueAtIndex"));
    arrayCount = reinterpret_cast<decltype(arrayCount)>(
        GetProcAddress(foundation, "CFArrayGetCount"));
    dataCreate = reinterpret_cast<decltype(dataCreate)>(
        GetProcAddress(foundation, "CFDataCreate"));
    dataBytes = reinterpret_cast<decltype(dataBytes)>(
        GetProcAddress(foundation, "CFDataGetBytePtr"));
    release = reinterpret_cast<decltype(release)>(
        GetProcAddress(foundation, "CFRelease"));
    retain = reinterpret_cast<decltype(retain)>(
        GetProcAddress(foundation, "CFRetain"));
    copyDescription = reinterpret_cast<decltype(copyDescription)>(
        GetProcAddress(foundation, "CFCopyDescription"));
    cfEqual = reinterpret_cast<decltype(cfEqual)>(
        GetProcAddress(foundation, "CFEqual"));
    stringCreateWithCString = reinterpret_cast<decltype(stringCreateWithCString)>(
        GetProcAddress(foundation, "CFStringCreateWithCString"));
    cfTypeArrayCallbacks = GetProcAddress(foundation, "kCFTypeArrayCallBacks");

    auto* simpleTarget = reinterpret_cast<void*>(
        GetProcAddress(media, "FigSimpleAlternateFilterCreate"));
    auto* sealTarget = reinterpret_cast<void*>(
        GetProcAddress(media, "FigAlternateFilterTreeCreateFilter"));

    if (!maxSampleRate || !treeCreate || !treeInsertLeaf || !treeSetFallback ||
        !allowableSubtypeCreate || !allowableMediaSubtypesName ||
        !arrayCreate || !arrayValue || !arrayCount || !dataCreate || !dataBytes ||
        !release || !retain ||
        !copyDescription || !cfEqual || !stringCreateWithCString || !cfTypeArrayCallbacks ||
        !simpleTarget || !sealTarget) {
        imageRejected.store(true, std::memory_order_release);
        if (writeLog) {
            writeLog(L"Highest ALAC quality filter hook disabled: required CoreMedia/CoreFoundation named exports missing");
        }
        return false;
    }

    if (!wrapperTagName) {
        wrapperTagName = stringCreateWithCString(nullptr, "AMExclusiveStrictGuard", 0x08000100);
        if (!wrapperTagName) return false;
    }

    if (!originalCreate &&
        MH_CreateHook(simpleTarget, reinterpret_cast<void*>(&HookSimpleCreate),
                      reinterpret_cast<void**>(&originalCreate)) != MH_OK) {
        return false;
    }
    if (!originalSeal &&
        MH_CreateHook(sealTarget, reinterpret_cast<void*>(&HookTreeSeal),
                      reinterpret_cast<void**>(&originalSeal)) != MH_OK) {
        return false;
    }

    const auto simpleStatus = MH_EnableHook(simpleTarget);
    if (simpleStatus != MH_OK && simpleStatus != MH_ERROR_ENABLED) return false;
    const auto sealStatus = MH_EnableHook(sealTarget);
    if (sealStatus != MH_OK && sealStatus != MH_ERROR_ENABLED) {
        MH_DisableHook(simpleTarget);
        return false;
    }

    if (!RunBehavioralSelfTest(media, foundation, reinterpret_cast<TreeCreateFilterFn>(sealTarget))) {
        MH_DisableHook(sealTarget);
        MH_DisableHook(simpleTarget);
        imageRejected.store(true, std::memory_order_release);
        if (writeLog) {
            writeLog(L"Highest ALAC quality filter hook disabled: CoreMedia named-export behavioral self-test failed");
        }
        return false;
    }

    installed = true;
    if (writeLog) {
        writeLog(L"Highest ALAC quality filter hook ready (named-export wrapper verified by self-test)");
    }
    return true;
}

void SetEnabled(bool value) noexcept {
    const bool previous = enabled.exchange(value, std::memory_order_acq_rel);
    if (previous != value) {
        policyGeneration.fetch_add(1, std::memory_order_acq_rel);
    }
}

std::int32_t CreateStrictLosslessFilter(SubtypeFactory factory, void* allocator,
                                        void* allowedSubtypes, std::uint16_t tier,
                                        void** output) {
    if (output) *output = nullptr;
    if (!enabled.load(std::memory_order_acquire) || !installed || !factory || !output ||
        creatingStrictFilter || (tier != 15 && tier != 20)) {
        return -1;
    }
    struct Scope {
        explicit Scope(std::uint16_t requestedTier) {
            creatingStrictFilter = true;
            wrappedStrictFilter = false;
            creatingStrictTier = requestedTier;
        }
        ~Scope() {
            creatingStrictFilter = false;
            wrappedStrictFilter = false;
            creatingStrictTier = 0;
        }
    } scope(tier);
    const auto result = factory(allocator, allowedSubtypes, nullptr, output);
    if (result != 0 || !wrappedStrictFilter) {
        if (*output) release(*output);
        *output = nullptr;
        return result != 0 ? result : -1;
    }
    return result;
}

} // namespace ammod::quality
