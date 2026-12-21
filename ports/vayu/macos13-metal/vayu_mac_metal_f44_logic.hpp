// vayu_mac_metal_f44_logic.hpp — Pure C++17 host-testable logic for F44-03:
//   1. Framebuffer-fetch missing-attachment nullTexture fallback policy
//      (fixes 377/377 refused CoreAnimation fixed_frag_lpf_cpf [[color(1)]] draws)
//   2. Process-wide specialization program cache key + bounded LRU + in-flight dedup
//      + per-pipeline ineffective-specialization backoff
//   3. Foreground-first gCompilerLock priority gate (eliminates 32.7 s stalls of
//      foreground/cached pipelines behind background specialise: compiles)
//   4. Boot-arg / env parsing (macos_fb_fetch_null, metal_fb_null, metal_nospec)
//      and MACOS_CACHE_BUILD pin validation
//
// SPDX-License-Identifier: MIT
#pragma once

#include <atomic>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <condition_variable>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace vayu::mac_metal_f44 {

// ============================================================================
// 1. Boot-arg / Env Parsing (whole-token exact matching)
// ============================================================================

inline bool isTokenSep(char c) {
    return c == '\0' || c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

// Finds a whole token "key" or "key=<val>" in bootargs.
// Returns true if found; if valueOut != nullptr, stores the value after '=' (or "" if standalone flag).
inline bool findBootArgToken(const char* bootargs, const char* key, std::string* valueOut = nullptr) {
    if (bootargs == nullptr || key == nullptr || key[0] == '\0') return false;
    const size_t klen = std::strlen(key);
    const char* p = bootargs;
    bool found = false;
    std::string lastVal;
    while (*p != '\0') {
        while (*p != '\0' && isTokenSep(*p)) ++p;
        if (*p == '\0') break;
        const char* start = p;
        while (*p != '\0' && !isTokenSep(*p)) ++p;
        const size_t tlen = static_cast<size_t>(p - start);
        if (tlen == klen && std::memcmp(start, key, klen) == 0) {
            found = true;
            lastVal.clear();
        } else if (tlen > klen && std::memcmp(start, key, klen) == 0 && start[klen] == '=') {
            found = true;
            lastVal.assign(start + klen + 1, tlen - klen - 1);
        }
    }
    if (found && valueOut != nullptr) {
        *valueOut = lastVal;
    }
    return found;
}

inline bool parseUnsignedStrict(const std::string& s, uint32_t* out) {
    if (s.empty() || out == nullptr) return false;
    uint64_t acc = 0;
    for (char c : s) {
        if (c < '0' || c > '9') return false;
        acc = acc * 10u + static_cast<uint64_t>(c - '0');
        if (acc > 0xffffffffull) return false;
    }
    *out = static_cast<uint32_t>(acc);
    return true;
}

enum class FbFetchNullMode : uint32_t {
    kStrict = 0,                // Default: refuse any missing [[color(N)]] framebuffer fetch
    kSecondaryAndDepthOnly = 1, // macos_fb_fetch_null=1 / metal_fb_null=1: [[color(1+)]] -> nullTexture; [[color(0)]] only in depth-only passes
    kAllColorTargets = 2,       // macos_fb_fetch_null=2: diagnostic override allowing [[color(0)]] fallback too
};

// Parses HAKIOS_METAL_FB_FETCH_NULL env override or bootargs (macos_fb_fetch_null / metal_fb_null).
// Default is kStrict (opt-in only).
inline FbFetchNullMode parseFbFetchNullMode(const char* bootargs, const char* envVal = nullptr) {
    if (envVal != nullptr && envVal[0] != '\0') {
        uint32_t v = 0;
        if (parseUnsignedStrict(std::string(envVal), &v)) {
            if (v >= 2u) return FbFetchNullMode::kAllColorTargets;
            if (v == 1u) return FbFetchNullMode::kSecondaryAndDepthOnly;
            return FbFetchNullMode::kStrict;
        }
    }
    std::string val;
    if (findBootArgToken(bootargs, "macos_fb_fetch_null", &val)) {
        if (val.empty()) return FbFetchNullMode::kSecondaryAndDepthOnly;
        uint32_t v = 0;
        if (parseUnsignedStrict(val, &v)) {
            if (v >= 2u) return FbFetchNullMode::kAllColorTargets;
            if (v == 1u) return FbFetchNullMode::kSecondaryAndDepthOnly;
            return FbFetchNullMode::kStrict;
        }
    }
    if (findBootArgToken(bootargs, "metal_fb_null", &val)) {
        if (val.empty()) return FbFetchNullMode::kSecondaryAndDepthOnly;
        uint32_t v = 0;
        if (parseUnsignedStrict(val, &v)) {
            if (v >= 2u) return FbFetchNullMode::kAllColorTargets;
            if (v == 1u) return FbFetchNullMode::kSecondaryAndDepthOnly;
            return FbFetchNullMode::kStrict;
        }
    }
    return FbFetchNullMode::kStrict;
}

// Accurate metal_nospec parser: standalone "metal_nospec" or "metal_nospec=1" disables specialisation;
// "metal_nospec=0" keeps specialisation enabled (fixing upstream strstr("metal_nospec") bug).
inline bool parseSpecDisabled(const char* bootargs) {
    std::string val;
    if (!findBootArgToken(bootargs, "metal_nospec", &val)) return false;
    if (val.empty()) return true;
    uint32_t v = 0;
    if (parseUnsignedStrict(val, &v)) return v != 0u;
    return false;
}

// Validates a pinned MACOS_CACHE_BUILD value (1..64 hex/alnum/_/- chars, no whitespace/shell metachars).
inline bool isValidCacheBuildPin(const char* pin) {
    if (pin == nullptr || pin[0] == '\0') return false;
    size_t len = 0;
    for (const char* p = pin; *p != '\0'; ++p) {
        const unsigned char c = static_cast<unsigned char>(*p);
        const bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
                        (c >= 'A' && c <= 'F') || (c >= 'g' && c <= 'z') ||
                        (c >= 'G' && c <= 'Z') || c == '_' || c == '-';
        if (!ok) return false;
        if (++len > 64u) return false;
    }
    return len > 0u;
}

// ============================================================================
// 2. Framebuffer-Fetch Null-Texture Fallback Policy (render.cpp)
// ============================================================================

struct FbFetchPassState {
    uint8_t fbTarget = 0;                // 0 = normal sampled texture, 1 = [[color(0)]], 2 = [[color(1)]], ...
    bool attachmentPresent = false;      // pass colorAttachment[fbTarget - 1] != nullptr
    uint32_t attachmentSlice = 0;        // pass colorAttachment[fbTarget - 1].slice
    bool hasAnyColorAttachment = false;  // any colorAttachment[0..7] != nullptr
    bool hasDepthAttachment = false;     // pass.depth != nullptr
    bool gmemActive = false;             // true when encoding a GMEM tiled pass
    bool nullTextureBound = false;       // CommandBuffer::draw bound queue_.nullTexture into slot
};

enum class FbFetchAction : uint8_t {
    kNotFbFetch = 0,
    kUseRealAttachmentSysmem = 1,
    kUseRealAttachmentGmem = 2,
    kUseNullTextureSysmem = 3,  // Always 1x1 zero sysmem descriptor (NEVER GMEM base!), keep BO alive
    kRefuseMissingAttachment = 4,
    kRefuseNonZeroSlice = 5,
};

inline bool fbFetchNullAllowed(FbFetchNullMode mode, uint8_t fbTarget, bool hasAnyColorAttachment, bool hasDepthAttachment) {
    if (fbTarget == 0u || mode == FbFetchNullMode::kStrict) return false;
    if (fbTarget >= 2u) return true;  // [[color(1+)]] allowed in modes 1 and 2
    // fbTarget == 1 ([[color(0)]]):
    if (mode == FbFetchNullMode::kAllColorTargets) return true;
    // Mode 1: keep [[color(0)]] strictly exact on color passes; only allow fallback on depth-only passes.
    return !hasAnyColorAttachment && hasDepthAttachment;
}

inline FbFetchAction decideFbFetchBinding(FbFetchNullMode mode, const FbFetchPassState& st) {
    if (st.fbTarget == 0u) return FbFetchAction::kNotFbFetch;
    if (st.attachmentPresent) {
        if (st.attachmentSlice != 0u) return FbFetchAction::kRefuseNonZeroSlice;
        return st.gmemActive ? FbFetchAction::kUseRealAttachmentGmem : FbFetchAction::kUseRealAttachmentSysmem;
    }
    if (fbFetchNullAllowed(mode, st.fbTarget, st.hasAnyColorAttachment, st.hasDepthAttachment) && st.nullTextureBound) {
        return FbFetchAction::kUseNullTextureSysmem;
    }
    return FbFetchAction::kRefuseMissingAttachment;
}

// Compute the GMEM open_->read bitmask for a stage's fbTarget slots:
// ONLY attachments that actually exist in the pass are marked as read!
inline uint32_t computeGmemReadMask(const uint8_t* fbTargets, uint32_t numTextureSlots, uint32_t presentAttachmentMask) {
    uint32_t readMask = 0u;
    if (fbTargets == nullptr) return 0u;
    for (uint32_t i = 0; i < numTextureSlots && i < 16u; ++i) {
        const uint8_t ft = fbTargets[i];
        if (ft == 0u || ft > 8u) continue;
        const uint32_t bit = 1u << (ft - 1u);
        if ((presentAttachmentMask & bit) != 0u) {
            readMask |= bit;
        }
    }
    return readMask;
}

// Thread-safe once-per-(pipeline, colorIndex) logger deduplicator with bounded memory.
class FbFetchLogOnce {
public:
    explicit FbFetchLogOnce(size_t maxKeys = 512u) : maxKeys_(maxKeys == 0u ? 1u : maxKeys) {}

    // Returns true ONLY on the first occurrence of (pipelineName, colorIndex).
    bool shouldLog(const std::string& pipelineName, uint32_t colorIndex) {
        total_.fetch_add(1u, std::memory_order_relaxed);
        std::string key = pipelineName;
        key.push_back('#');
        key += std::to_string(colorIndex);
        std::lock_guard<std::mutex> g(lock_);
        if (seen_.find(key) != seen_.end()) return false;
        if (seen_.size() < maxKeys_) {
            seen_.insert(std::move(key));
        }
        unique_.fetch_add(1u, std::memory_order_relaxed);
        return true;
    }

    uint64_t totalFallbacks() const { return total_.load(std::memory_order_relaxed); }
    uint64_t uniquePipelinesLogged() const { return unique_.load(std::memory_order_relaxed); }

private:
    size_t maxKeys_;
    std::mutex lock_;
    std::unordered_set<std::string> seen_;
    std::atomic<uint64_t> total_{0};
    std::atomic<uint64_t> unique_{0};
};

// ============================================================================
// 3. Specialization Cache Key, Bounded Process-Wide LRU, & Efficiency Backoff
// ============================================================================

struct SpecConstantValue {
    uint32_t index = 0;
    uint64_t bits = 0;
};

struct SpecCacheKey {
    uint64_t hi = 0;
    uint64_t lo = 0;
    uint32_t specBinding = 0;
    uint32_t specLength = 0;

    bool operator==(const SpecCacheKey& o) const {
        return hi == o.hi && lo == o.lo && specBinding == o.specBinding && specLength == o.specLength;
    }
};

struct SpecCacheKeyHash {
    size_t operator()(const SpecCacheKey& k) const noexcept {
        uint64_t x = k.hi ^ (k.lo * 0x9e3779b97f4a7c15ull) ^ (static_cast<uint64_t>(k.specBinding) << 32) ^ k.specLength;
        x ^= x >> 33;
        x *= 0xff51afd7ed558ccdull;
        x ^= x >> 33;
        return static_cast<size_t>(x);
    }
};

inline uint64_t fnv1a64(const void* data, size_t len, uint64_t seed = 0xcbf29ce484222325ull) {
    uint64_t h = seed;
    const auto* p = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < len; ++i) {
        h = (h ^ p[i]) * 0x100000001b3ull;
    }
    return h;
}

// Deterministic 128-bit specialization cache key incorporating pipeline signature,
// fragment bitcode identity, function constants, binding index, and constant-buffer bytes.
inline SpecCacheKey computeSpecCacheKey(uint64_t pipelineSig,
                                        uint64_t fsAirHash,
                                        size_t fsAirLen,
                                        const SpecConstantValue* fsConstants,
                                        uint32_t fsConstantCount,
                                        uint32_t specBinding,
                                        const uint8_t* specBytes,
                                        size_t specLength) {
    uint64_t h0 = 0xcbf29ce484222325ull;
    uint64_t h1 = 0x84222325cbf29ce4ull;
    auto mix = [&](const void* p, size_t n) {
        const auto* b = static_cast<const uint8_t*>(p);
        for (size_t i = 0; i < n; ++i) {
            h0 = (h0 ^ b[i]) * 0x100000001b3ull;
            h1 = (h1 ^ b[i]) * 0x1000193ull + (h1 >> 29);
        }
    };
    const uint64_t hdr[4] = {pipelineSig, fsAirHash, static_cast<uint64_t>(fsAirLen),
                             (static_cast<uint64_t>(specBinding) << 32) | static_cast<uint64_t>(fsConstantCount)};
    mix(hdr, sizeof(hdr));
    if (fsConstants != nullptr) {
        for (uint32_t i = 0; i < fsConstantCount; ++i) {
            mix(&fsConstants[i].index, sizeof(fsConstants[i].index));
            mix(&fsConstants[i].bits, sizeof(fsConstants[i].bits));
        }
    }
    const uint64_t blen = static_cast<uint64_t>(specLength);
    mix(&blen, sizeof(blen));
    if (specBytes != nullptr && specLength > 0u) {
        mix(specBytes, specLength);
    }
    return SpecCacheKey{h0, h1, specBinding, static_cast<uint32_t>(specLength)};
}

enum class SpecAcquireResult : uint8_t {
    kHit = 0,          // Found ready entry in process-wide cache (<1 ms, zero compile!)
    kInFlight = 1,     // Another pipeline/draw is already compiling this exact key
    kFailedCached = 2, // Previously failed; do not spam retries
    kStartCompile = 3, // Caller owns compiling this key and must call finishCompile or failCompile
};

// Thread-safe bounded process-wide specialization cache (zero dependency on gCompilerLock).
template <typename T>
class SpecProgramCache {
public:
    explicit SpecProgramCache(size_t capacity = 256u)
        : capacity_(capacity == 0u ? 1u : capacity) {}

    SpecAcquireResult acquire(const SpecCacheKey& key, std::shared_ptr<T>* outValue) {
        std::lock_guard<std::mutex> g(lock_);
        auto it = map_.find(key);
        if (it != map_.end()) {
            lru_.splice(lru_.begin(), lru_, it->second.lruIt);
            if (it->second.state == State::kReady) {
                hits_.fetch_add(1u, std::memory_order_relaxed);
                if (outValue != nullptr) *outValue = it->second.value;
                return SpecAcquireResult::kHit;
            }
            if (it->second.state == State::kPending) {
                dedupInFlight_.fetch_add(1u, std::memory_order_relaxed);
                return SpecAcquireResult::kInFlight;
            }
            return SpecAcquireResult::kFailedCached;
        }
        evictIfFullLocked();
        lru_.push_front(key);
        map_.emplace(key, Entry{State::kPending, nullptr, lru_.begin()});
        misses_.fetch_add(1u, std::memory_order_relaxed);
        return SpecAcquireResult::kStartCompile;
    }

    void finishCompile(const SpecCacheKey& key, std::shared_ptr<T> value) {
        std::lock_guard<std::mutex> g(lock_);
        auto it = map_.find(key);
        if (it != map_.end()) {
            it->second.state = value != nullptr ? State::kReady : State::kFailed;
            it->second.value = std::move(value);
            lru_.splice(lru_.begin(), lru_, it->second.lruIt);
            return;
        }
        evictIfFullLocked();
        lru_.push_front(key);
        map_.emplace(key, Entry{value != nullptr ? State::kReady : State::kFailed, std::move(value), lru_.begin()});
    }

    void failCompile(const SpecCacheKey& key) {
        finishCompile(key, nullptr);
    }

    size_t size() const {
        std::lock_guard<std::mutex> g(lock_);
        return map_.size();
    }

    uint64_t hits() const { return hits_.load(std::memory_order_relaxed); }
    uint64_t misses() const { return misses_.load(std::memory_order_relaxed); }
    uint64_t dedupInFlight() const { return dedupInFlight_.load(std::memory_order_relaxed); }

private:
    enum class State : uint8_t { kPending, kReady, kFailed };
    struct Entry {
        State state;
        std::shared_ptr<T> value;
        typename std::list<SpecCacheKey>::iterator lruIt;
    };

    void evictIfFullLocked() {
        while (map_.size() >= capacity_ && !lru_.empty()) {
            const SpecCacheKey victim = lru_.back();
            map_.erase(victim);
            lru_.pop_back();
        }
    }

    mutable std::mutex lock_;
    size_t capacity_;
    std::list<SpecCacheKey> lru_;
    std::unordered_map<SpecCacheKey, Entry, SpecCacheKeyHash> map_;
    std::atomic<uint64_t> hits_{0};
    std::atomic<uint64_t> misses_{0};
    std::atomic<uint64_t> dedupInFlight_{0};
};

// Per-pipeline ineffective-specialization backoff tracker:
// Stops spawning 62 x 30 s no-op compilations when a pipeline's uber shader
// barely shrinks (<10% word reduction) after >= 2000 ms twice consecutively
// (e.g. fixed_vert_lpf_spc+fixed_frag_lpf_cpf: 24,160 -> 23,872 words in 32.7 s),
// while never throttling genuine shrinks (fixed_vert_lpf_gen: 32,000 -> 288 words)
// or fast cached compiles (< 2000 ms).
class SpecEfficiencyTracker {
public:
    static constexpr double kSlowThresholdMs = 2000.0;
    static constexpr uint32_t kMaxIneffectiveStreak = 2u;

    bool recordResult(uint32_t baseWords, uint32_t specWords, double elapsedMs) {
        const bool slow = elapsedMs >= kSlowThresholdMs;
        const bool minimalShrink = (baseWords > 0u) && (static_cast<uint64_t>(specWords) * 10ull > static_cast<uint64_t>(baseWords) * 9ull);
        if (slow && minimalShrink) {
            if (++streak_ >= kMaxIneffectiveStreak) {
                paused_ = true;
            }
        } else {
            streak_ = 0u;
        }
        return paused_;
    }

    bool isPaused() const { return paused_; }
    uint32_t streak() const { return streak_; }

private:
    uint32_t streak_ = 0u;
    bool paused_ = false;
};

// ============================================================================
// 4. Foreground-First Compiler Priority Gate (compiler.cpp)
// ============================================================================

// Ensures:
//   - Foreground compilations (compileStage with known == nullptr, compileAir)
//     ALWAYS enter gCompilerLock ahead of background specializations (known != nullptr).
//   - Background specializations wait while any foreground compile is pending/active,
//     and yield between preamble passes so foreground pipelines never wait 32.7 s.
//   - Disk cache saves (write + fsync + rename) happen AFTER releasing the gate!
class CompilerPriorityGate {
public:
    class Guard {
    public:
        Guard(CompilerPriorityGate& gate, bool isBackground)
            : gate_(gate), isBackground_(isBackground) {
            lock();
        }
        ~Guard() { unlock(); }

        Guard(const Guard&) = delete;
        Guard& operator=(const Guard&) = delete;

        void unlock() {
            if (!locked_) return;
            locked_ = false;
            if (!isBackground_) {
                gate_.foregroundWaiting_.fetch_sub(1u, std::memory_order_acq_rel);
            }
            lock_.unlock();
            gate_.cv_.notify_all();
        }

        // Release briefly (e.g. between with-preamble and without-preamble compile)
        // so any waiting foreground compile runs immediately.
        void yieldAndRelock() {
            unlock();
            lock();
        }

    private:
        void lock() {
            if (locked_) return;
            if (!isBackground_) {
                gate_.foregroundWaiting_.fetch_add(1u, std::memory_order_acq_rel);
                lock_ = std::unique_lock<std::mutex>(gate_.mu_);
            } else {
                lock_ = std::unique_lock<std::mutex>(gate_.mu_);
                gate_.cv_.wait(lock_, [&] {
                    return gate_.foregroundWaiting_.load(std::memory_order_acquire) == 0u;
                });
            }
            locked_ = true;
        }

        CompilerPriorityGate& gate_;
        bool isBackground_;
        bool locked_ = false;
        std::unique_lock<std::mutex> lock_;
    };

    uint32_t foregroundWaiting() const {
        return foregroundWaiting_.load(std::memory_order_acquire);
    }

private:
    std::mutex mu_;
    std::condition_variable cv_;
    std::atomic<uint32_t> foregroundWaiting_{0};
};

}  // namespace vayu::mac_metal_f44
