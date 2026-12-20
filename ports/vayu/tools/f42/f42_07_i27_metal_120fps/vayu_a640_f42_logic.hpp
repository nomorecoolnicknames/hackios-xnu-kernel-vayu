// vayu_a640_f42_logic.hpp -- Pure C++17 Adreno 640 (SM8150, A6xx gen2) Metal 115-120 FPS Turbo logic (Round F42-07).
//
// Host-testable, dependency-free C++17 logic shared by HakiosMetal (hakios_turbo_logic.hpp, texture.cpp)
// and host ASan+UBSan unit tests (test_f42_07_metal.cpp).
//
// Key F42-07 invariants (verified against live i27-f41 vs i27-f41b telemetry on POCO X3 Pro / vayu):
//   1. VAYU_A640_GMEM_MIN_DRAWS_TURBO = 24u (down from F41's 48u which evicted 36-draw Liquid Glass UI passes
//      into SYSMEM with 0.0 GMEM passes):
//        * 24..36+ draw Liquid Glass passes STAY in GMEM
//        * 1-draw blits and 2..11-draw simple passes (peak < 24/2 = 12) take SYSMEM directly (zero dual-encode)
//        * 12..23-draw passes dual-encode and settle to SYSMEM unless draw count grows >= 24
//   2. RT-UBWC remains strictly OFF by default (VAYU_A640_RT_UBWC_DEFAULT = 0u, vayu_metal_rt_ubwc=0):
//      only read-only non-IOSurface 4-BPP textures may use UBWC.
//   3. A640 gen2 LRZ (chip_id 0x06040001): GRAS_LRZ_CNTL strictly masked to bits [4:0] (0x1f),
//      ZERO A650+ gen3 bits (0x3fc0).
//   4. 64-byte linear pitchalign / FETCHSIZE (A6XX_TEX_CONST_2_PITCHALIGN [3:0] = log2(pitchalign / 64))
//      for IOSurface / GEM linear imports: computes min(ctz(pitch) - 6, log2(bpp), 15), guarantees
//      pitch % (64 << pitchAlign) == 0, and detects non-64B-aligned surfaces that require CPU copy fallback.
//   5. Preserves arm64e pac_ret=0 buildability (pure C++17 constexpr/inline helpers, zero asm / external symbols).
//
// SPDX-License-Identifier: MIT
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>

namespace hakios::metal::turbo::f42 {

// --- F42-07 Adreno 640 Turbo Constants ------------------------------------------------------------------------------

inline constexpr uint32_t VAYU_A640_GMEM_MIN_DRAWS_TURBO = 24u;
inline constexpr uint32_t VAYU_A640_GMEM_MIN_DRAWS_STOCK = 56u;
inline constexpr uint32_t VAYU_A640_GMEM_SYSMEM_FAST_MAX_PEAK = VAYU_A640_GMEM_MIN_DRAWS_TURBO / 2u;  // 12 (< 12 => 1..11)

inline constexpr uint32_t VAYU_A640_RT_UBWC_DEFAULT = 0u;  // vayu_metal_rt_ubwc=0 strictly OFF

inline constexpr uint32_t VAYU_A640_LRZ_GEN2_MASK = 0x1fu;
inline constexpr uint32_t VAYU_A640_LRZ_GEN3_FORBIDDEN_MASK = 0x3fc0u;

inline constexpr uint32_t VAYU_A640_LINEAR_PITCH_ALIGN_MIN = 64u;
inline constexpr uint32_t VAYU_A640_PITCHALIGN_FIELD_MAX = 15u;  // 4-bit A6XX_TEX_CONST_2_PITCHALIGN [3:0]
inline constexpr uint32_t VAYU_A640_GMEM_GRANULE_W = 16u;
inline constexpr uint32_t VAYU_A640_GMEM_GRANULE_H = 4u;

inline constexpr size_t VAYU_A640_SHADER_L1_CACHE_ENTRIES = 256u;

// --- Bit & Alignment Primitives -------------------------------------------------------------------------------------

inline constexpr uint32_t log2Floor32(uint32_t v) {
    if (v <= 1u) return 0u;
    uint32_t r = 0u;
    while ((v >> (r + 1u)) != 0u) {
        r++;
    }
    return r;
}

inline constexpr uint32_t ctz64(uint64_t v) {
    if (v == 0ull) return 0u;
    uint32_t n = 0u;
    while ((v & 1ull) == 0ull) {
        v >>= 1u;
        n++;
    }
    return n;
}

inline constexpr uint32_t alignUpU32(uint32_t v, uint32_t align) {
    return (align == 0u) ? v : ((v + align - 1u) / align) * align;
}

inline constexpr uint64_t alignUpU64(uint64_t v, uint64_t align) {
    return (align == 0ull) ? v : ((v + align - 1ull) / align) * align;
}

// --- 1. hm_gmem_draws=24 Pass Classification ------------------------------------------------------------------------

inline constexpr uint32_t effectiveGmemMinDraws(bool turboEnabled, int bootArgOverride = -1) {
    if (bootArgOverride >= 0) {
        return static_cast<uint32_t>(bootArgOverride);
    }
    return turboEnabled ? VAYU_A640_GMEM_MIN_DRAWS_TURBO : VAYU_A640_GMEM_MIN_DRAWS_STOCK;
}

enum class PassRoute : uint8_t {
    kSysmemDirect = 0,  // Encoded once for SYSMEM (zero dual-encode / binning overhead)
    kDualEncode = 1,    // Recorded both GMEM + SYSMEM; settled at closePass() by draws >= gmemMinDraws
    kGmemDirect = 2,    // Encoded directly for GMEM (empirical turboTuner_ mode when gmemMinDraws == 0)
};

enum class FinalRoute : uint8_t {
    kSysmem = 0,
    kGmem = 1,
};

struct PassOpenInput {
    bool gmemEnabled = true;
    bool planValid = true;
    bool tileable = true;
    bool turboEnabled = true;
    bool isBlitOrCopy = false;
    uint32_t gmemMinDraws = VAYU_A640_GMEM_MIN_DRAWS_TURBO;
    uint32_t lastDraws = 0u;
    uint32_t peakDraws = 0u;
    bool autotunerPrefersGmem = false;  // Used only when gmemMinDraws == 0 (empirical turboTuner_ mode)
};

struct PassOpenDecision {
    PassRoute route = PassRoute::kSysmemDirect;
    bool gmem = false;
    bool dual = false;
    const char* reason = "";
};

struct PassEndToEndDecision {
    PassOpenDecision open{};
    FinalRoute finalRoute = FinalRoute::kSysmem;
};

// Mirrors CommandBuffer::draw() open-pass classification in hakios-metal/src/render.cpp.
inline constexpr PassOpenDecision classifyPassOpen(const PassOpenInput& in) {
    if (!in.gmemEnabled || !in.planValid || !in.tileable) {
        return {PassRoute::kSysmemDirect, false, false, "gmem ineligible"};
    }
    if (in.isBlitOrCopy) {
        return {PassRoute::kSysmemDirect, false, false, "blit/copy SYSMEM fast-path"};
    }
    if (in.gmemMinDraws != 0u) {
        if (in.turboEnabled && in.lastDraws != 0u && in.lastDraws <= 1u) {
            return {PassRoute::kSysmemDirect, false, false, "turbo 1-draw SYSMEM fast-path"};
        }
        if (in.peakDraws != 0u && in.peakDraws < (in.gmemMinDraws / 2u)) {
            return {PassRoute::kSysmemDirect, false, false, "peak < gmemMinDraws/2 SYSMEM fast-path"};
        }
        return {PassRoute::kDualEncode, true, true, "dual-encode GMEM candidate"};
    }
    // gmemMinDraws == 0: empirical turboTuner_ EMA mode
    if (in.turboEnabled && in.lastDraws != 0u && in.lastDraws <= 1u) {
        return {PassRoute::kSysmemDirect, false, false, "turbo 1-draw SYSMEM fast-path"};
    }
    if (in.autotunerPrefersGmem) {
        return {PassRoute::kGmemDirect, true, false, "empirical turboTuner GMEM"};
    }
    return {PassRoute::kSysmemDirect, false, false, "empirical turboTuner SYSMEM"};
}

// Mirrors CommandBuffer::closePass() settlement in hakios-metal/src/render.cpp.
inline constexpr FinalRoute classifyPassClose(const PassOpenDecision& open, uint32_t actualDraws,
                                              uint32_t gmemMinDraws = VAYU_A640_GMEM_MIN_DRAWS_TURBO) {
    if (open.dual) {
        return (actualDraws >= gmemMinDraws) ? FinalRoute::kGmem : FinalRoute::kSysmem;
    }
    return open.gmem ? FinalRoute::kGmem : FinalRoute::kSysmem;
}

inline constexpr PassEndToEndDecision classifyPassEndToEnd(const PassOpenInput& in, uint32_t actualDraws) {
    const PassOpenDecision open = classifyPassOpen(in);
    const FinalRoute fin = classifyPassClose(open, actualDraws, in.gmemMinDraws);
    return {open, fin};
}

// --- 2. 64-Byte Linear pitchalign / FETCHSIZE Calculator (IOSurface / GEM Imports) ----------------------------------

inline constexpr bool isLinearPitch64Aligned(uint64_t pitchBytes) {
    return pitchBytes >= VAYU_A640_LINEAR_PITCH_ALIGN_MIN &&
           (pitchBytes % VAYU_A640_LINEAR_PITCH_ALIGN_MIN) == 0ull;
}

inline constexpr uint64_t alignLinearPitch64(uint32_t width, uint32_t bpp) {
    if (width == 0u || bpp == 0u) return 0ull;
    return alignUpU64(static_cast<uint64_t>(width) * static_cast<uint64_t>(bpp), VAYU_A640_LINEAR_PITCH_ALIGN_MIN);
}

// Raw A6xx FETCHSIZE == PITCHALIGN = ctz(pitch) - 6 (log2(pitch_alignment / 64)), clamped to 4-bit field [0..15].
// Returns 0 if pitch is not a positive multiple of 64 bytes.
inline constexpr uint32_t computeRawFetchSize(uint64_t pitchBytes) {
    if (!isLinearPitch64Aligned(pitchBytes)) return 0u;
    const uint32_t tz = ctz64(pitchBytes);
    const uint32_t raw = (tz >= 6u) ? (tz - 6u) : 0u;
    return (raw > VAYU_A640_PITCHALIGN_FIELD_MAX) ? VAYU_A640_PITCHALIGN_FIELD_MAX : raw;
}

// Canonical A640 linear TEX_CONST_2.PITCHALIGN (FETCHSIZE) for imported IOSurface / GEM linear textures:
//   min(ctz(pitch) - 6, log2(bpp), 15).
// Matches Mesa Freedreno fdl6_layout.c / fd6_view.c (PITCHALIGN = layout->pitchalign - 6) and guarantees:
//   1. pitchBytes % (64ull << pitchAlign) == 0 (hardware TP fetch + fake_gpu invariant)
//   2. pitchAlign <= log2(bpp) (never over-aligns past texturePitch's 64*bpp cadence)
//   3. pitchAlign <= 15 (fits A6XX_TEX_CONST_2_PITCHALIGN [3:0] with zero truncation)
inline constexpr uint32_t computeLinearPitchAlign(uint64_t pitchBytes, uint32_t bpp) {
    if (!isLinearPitch64Aligned(pitchBytes) || bpp == 0u) return 0u;
    const uint32_t raw = computeRawFetchSize(pitchBytes);
    const uint32_t maxByBpp = log2Floor32(bpp);
    const uint32_t capped = (raw < maxByBpp) ? raw : maxByBpp;
    return (capped > VAYU_A640_PITCHALIGN_FIELD_MAX) ? VAYU_A640_PITCHALIGN_FIELD_MAX : capped;
}

// Sanitizes a linear texture descriptor's PITCHALIGN field (used in Texture::sampledDescriptor / levelDescriptor):
//   - If requestedPitchAlign == ~0u (sentinel) or would violate pitchBytes % (64 << k) == 0,
//     recomputes from (pitchBytes, bpp) via computeLinearPitchAlign().
//   - Otherwise preserves requestedPitchAlign clamped to [0, min(computeRawFetchSize(pitchBytes), 15)].
inline constexpr uint32_t sanitizeDescriptorPitchAlign(uint64_t pitchBytes, uint32_t bpp, uint32_t requestedPitchAlign) {
    if (!isLinearPitch64Aligned(pitchBytes) || bpp == 0u) return 0u;
    const uint32_t rawMax = computeRawFetchSize(pitchBytes);
    if (requestedPitchAlign == ~0u) {
        return computeLinearPitchAlign(pitchBytes, bpp);
    }
    if (requestedPitchAlign > rawMax || requestedPitchAlign > VAYU_A640_PITCHALIGN_FIELD_MAX) {
        return computeLinearPitchAlign(pitchBytes, bpp);
    }
    return requestedPitchAlign;
}

struct LinearPitchLayout {
    bool valid = false;
    bool needsCpuCopyFallback = false;
    uint64_t pitchBytes = 0ull;
    uint64_t recommendedPitch64 = 0ull;
    uint32_t ctzPitch = 0u;
    uint32_t fetchSize = 0u;               // Raw ctz(pitch) - 6 clamped to [0..15]
    uint32_t pitchAlign = 0u;              // A6XX_TEX_CONST_2_PITCHALIGN [3:0] = min(fetchSize, log2(bpp))
    uint32_t alignUnitBytes = 0u;          // 64u << pitchAlign (always divides pitchBytes when valid)
    uint32_t texConst2PitchAlignBits = 0u; // Encoded TEX_CONST_2[3:0]
    uint64_t gmemGranulePitchMin = 0ull;   // alignUp(width, 16) * bpp
    bool gmemGranulePitchOk = false;       // True iff pitch holds 16-pixel GMEM event blit granules
};

inline constexpr bool isSupportedLinearBpp(uint32_t bpp) {
    return bpp == 1u || bpp == 2u || bpp == 4u || bpp == 8u || bpp == 16u;
}

// Audits an imported IOSurface / GEM linear buffer for zero-copy Adreno 640 TP + RB import.
inline constexpr LinearPitchLayout analyzeImportedLinearSurface(uint32_t width, uint32_t height, uint32_t bpp,
                                                                uint64_t rowBytes, uint64_t offsetBytes,
                                                                uint64_t bufferSize) {
    LinearPitchLayout out{};
    if (width == 0u || height == 0u || !isSupportedLinearBpp(bpp)) {
        return out;
    }
    out.pitchBytes = rowBytes;
    out.recommendedPitch64 = alignLinearPitch64(width, bpp);
    out.gmemGranulePitchMin = static_cast<uint64_t>(alignUpU32(width, VAYU_A640_GMEM_GRANULE_W)) * static_cast<uint64_t>(bpp);

    const uint64_t minRowBytes = static_cast<uint64_t>(width) * static_cast<uint64_t>(bpp);
    if (!isLinearPitch64Aligned(rowBytes) || (offsetBytes % VAYU_A640_LINEAR_PITCH_ALIGN_MIN) != 0ull) {
        out.valid = false;
        out.needsCpuCopyFallback = true;
        return out;
    }
    if (rowBytes < minRowBytes) {
        out.valid = false;
        out.needsCpuCopyFallback = true;
        return out;
    }
    // Overflow-safe buffer bounds check (matches Texture::wrapSurface SMMU guard).
    if (offsetBytes > bufferSize) {
        out.valid = false;
        out.needsCpuCopyFallback = false;
        return out;
    }
    const uint64_t avail = bufferSize - offsetBytes;
    if (rowBytes > avail / static_cast<uint64_t>(height)) {
        out.valid = false;
        out.needsCpuCopyFallback = false;
        return out;
    }

    out.valid = true;
    out.needsCpuCopyFallback = false;
    out.ctzPitch = ctz64(rowBytes);
    out.fetchSize = computeRawFetchSize(rowBytes);
    out.pitchAlign = computeLinearPitchAlign(rowBytes, bpp);
    out.alignUnitBytes = VAYU_A640_LINEAR_PITCH_ALIGN_MIN << out.pitchAlign;
    out.texConst2PitchAlignBits = out.pitchAlign & 0xfu;
    out.gmemGranulePitchOk = (rowBytes >= out.gmemGranulePitchMin);
    return out;
}

// --- 3. A640 gen2 LRZ (0x1f Mask, Zero gen3 0x3fc0 Bits) ------------------------------------------------------------

inline constexpr uint32_t encodeA640Gen2LrzCntl(bool enable, bool zTestEnable, bool lrzWrite,
                                                bool isGreater, bool fastClearEnable) {
    if (!enable) return 0u;
    const uint32_t bits = 0x01u |
                          (lrzWrite ? 0x02u : 0u) |
                          (isGreater ? 0x04u : 0u) |
                          (fastClearEnable ? 0x08u : 0u) |
                          (zTestEnable ? 0x10u : 0u);
    return bits & VAYU_A640_LRZ_GEN2_MASK;
}

inline constexpr bool isA640Gen2LrzCntlSafe(uint32_t grasLrzCntl) {
    return (grasLrzCntl & ~VAYU_A640_LRZ_GEN2_MASK) == 0u &&
           (grasLrzCntl & VAYU_A640_LRZ_GEN3_FORBIDDEN_MASK) == 0u;
}

// --- 4. RT-UBWC Strictly OFF Gate (vayu_metal_rt_ubwc=0) ------------------------------------------------------------

inline constexpr bool isRtUbwcPermitted(int rtUbwcBootArg = static_cast<int>(VAYU_A640_RT_UBWC_DEFAULT)) {
    // RT-UBWC remains strictly OFF on A640 (5 proven F41-06 blockers: kClear refusal, zeroed flag-buffer hang,
    // BGRA8 XYZW/WZYX RB-TP swap mismatch, blit-from-compressed refusal, and Texture::view() dropped UBWC).
    (void)rtUbwcBootArg;
    return false;
}

inline constexpr bool isUbwcTargetAllowed(bool isRenderTarget, bool isIOSurface, bool isCpuAccessible,
                                          uint32_t bpp, int rtUbwcBootArg = static_cast<int>(VAYU_A640_RT_UBWC_DEFAULT)) {
    if (isIOSurface || isCpuAccessible || bpp != 4u) return false;
    if (isRenderTarget) return isRtUbwcPermitted(rtUbwcBootArg);
    return true;
}

}  // namespace hakios::metal::turbo::f42
