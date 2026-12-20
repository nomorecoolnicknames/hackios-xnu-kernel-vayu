// test_f42_07_metal.cpp -- Host C++17 ASan+UBSan unit test suite for F42-07 Adreno 640 Metal 115-120 FPS Turbo.
//
// Build & run:
//   python-zig c++ -std=c++17 -O2 -Wall -Wextra -Werror -fsanitize=address,undefined \
//       test_f42_07_metal.cpp -o test_f42_07_metal && ./test_f42_07_metal

#include "vayu_a640_f42_logic.hpp"

#include <cstdint>
#include <cstdio>
#include <cstdlib>

namespace f42 = hakios::metal::turbo::f42;

static uint64_t gPass = 0;
static uint64_t gFail = 0;

#define CHECK(cond)                                                                                     \
    do {                                                                                                \
        if (cond) {                                                                                     \
            gPass++;                                                                                    \
        } else {                                                                                        \
            gFail++;                                                                                    \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                        \
        }                                                                                               \
    } while (0)

static void test_constants_and_defaults() {
    CHECK(f42::VAYU_A640_GMEM_MIN_DRAWS_TURBO == 24u);
    CHECK(f42::VAYU_A640_GMEM_MIN_DRAWS_STOCK == 56u);
    CHECK(f42::VAYU_A640_GMEM_SYSMEM_FAST_MAX_PEAK == 12u);
    CHECK(f42::VAYU_A640_RT_UBWC_DEFAULT == 0u);
    CHECK(f42::VAYU_A640_LRZ_GEN2_MASK == 0x1fu);
    CHECK(f42::VAYU_A640_LRZ_GEN3_FORBIDDEN_MASK == 0x3fc0u);
    CHECK(f42::VAYU_A640_LINEAR_PITCH_ALIGN_MIN == 64u);
    CHECK(f42::VAYU_A640_SHADER_L1_CACHE_ENTRIES == 256u);

    CHECK(f42::effectiveGmemMinDraws(true, -1) == 24u);
    CHECK(f42::effectiveGmemMinDraws(false, -1) == 56u);
    CHECK(f42::effectiveGmemMinDraws(true, 0) == 0u);
    CHECK(f42::effectiveGmemMinDraws(true, 48) == 48u);
    CHECK(f42::effectiveGmemMinDraws(false, 24) == 24u);
}

static void test_liquid_glass_36_draws_stay_in_gmem() {
    // Regression proof against i27-f41 (hm_gmem_draws=48) where 36-draw Liquid Glass passes got evicted to SYSMEM!
    {
        f42::PassOpenInput f41In{};
        f41In.gmemMinDraws = 48u;
        f41In.peakDraws = 36u;
        f41In.lastDraws = 36u;
        const auto f41Res = f42::classifyPassEndToEnd(f41In, 36u);
        CHECK(f41Res.open.route == f42::PassRoute::kDualEncode);
        CHECK(f41Res.finalRoute == f42::FinalRoute::kSysmem);  // Confirmed F41 regression!
    }

    // F42-07 (hm_gmem_draws=24): 36-draw Liquid Glass passes STAY in GMEM (both cold first-frame & warm steady-state).
    for (uint32_t peak : {0u, 12u, 24u, 36u, 48u, 80u}) {
        f42::PassOpenInput in{};
        in.gmemMinDraws = f42::VAYU_A640_GMEM_MIN_DRAWS_TURBO;
        in.peakDraws = peak;
        in.lastDraws = peak;
        const auto res = f42::classifyPassEndToEnd(in, 36u);
        CHECK(res.open.route == f42::PassRoute::kDualEncode);
        CHECK(res.open.gmem);
        CHECK(res.open.dual);
        CHECK(res.finalRoute == f42::FinalRoute::kGmem);
    }

    // Exact boundary at 24..64 draws: every pass with >= 24 draws chooses GMEM.
    for (uint32_t draws = 24u; draws <= 64u; draws++) {
        f42::PassOpenInput in{};
        in.gmemMinDraws = 24u;
        in.peakDraws = draws;
        in.lastDraws = draws;
        const auto res = f42::classifyPassEndToEnd(in, draws);
        CHECK(res.open.route == f42::PassRoute::kDualEncode);
        CHECK(res.finalRoute == f42::FinalRoute::kGmem);
    }

    // Ramp-up animation: pass had 15 draws previously (>= 12), jumps to 36 draws -> immediately gets GMEM!
    {
        f42::PassOpenInput in{};
        in.gmemMinDraws = 24u;
        in.peakDraws = 15u;
        in.lastDraws = 15u;
        const auto res = f42::classifyPassEndToEnd(in, 36u);
        CHECK(res.open.route == f42::PassRoute::kDualEncode);
        CHECK(res.finalRoute == f42::FinalRoute::kGmem);
    }
}

static void test_simple_blits_1_to_11_choose_sysmem() {
    // 1-draw full-screen blit / copy / FSR pass -> turbo 1-draw SYSMEM fast-path (ZERO dual encode!).
    {
        f42::PassOpenInput in{};
        in.gmemMinDraws = 24u;
        in.lastDraws = 1u;
        in.peakDraws = 40u;  // Even if peak was previously high, last==1 hits 1-draw fast-path
        const auto res = f42::classifyPassEndToEnd(in, 1u);
        CHECK(res.open.route == f42::PassRoute::kSysmemDirect);
        CHECK(!res.open.dual);
        CHECK(!res.open.gmem);
        CHECK(res.finalRoute == f42::FinalRoute::kSysmem);
    }

    // 1..11-draw blits / simple compositing passes (peak < 24/2 = 12) -> direct SYSMEM (ZERO dual encode!).
    for (uint32_t draws = 1u; draws <= 11u; draws++) {
        f42::PassOpenInput in{};
        in.gmemMinDraws = 24u;
        in.lastDraws = draws;
        in.peakDraws = draws;
        const auto res = f42::classifyPassEndToEnd(in, draws);
        CHECK(res.open.route == f42::PassRoute::kSysmemDirect);
        CHECK(!res.open.dual);
        CHECK(!res.open.gmem);
        CHECK(res.finalRoute == f42::FinalRoute::kSysmem);
    }

    // 12..23-draw medium passes dual-encode and settle to SYSMEM when actual draws < 24.
    for (uint32_t draws = 12u; draws <= 23u; draws++) {
        f42::PassOpenInput in{};
        in.gmemMinDraws = 24u;
        in.lastDraws = draws;
        in.peakDraws = draws;
        const auto res = f42::classifyPassEndToEnd(in, draws);
        CHECK(res.open.route == f42::PassRoute::kDualEncode);
        CHECK(res.finalRoute == f42::FinalRoute::kSysmem);
    }

    // Explicit blit/copy always SYSMEM regardless of draw count.
    {
        f42::PassOpenInput in{};
        in.isBlitOrCopy = true;
        in.peakDraws = 40u;
        in.lastDraws = 40u;
        const auto res = f42::classifyPassEndToEnd(in, 40u);
        CHECK(res.open.route == f42::PassRoute::kSysmemDirect);
        CHECK(res.finalRoute == f42::FinalRoute::kSysmem);
    }

    // Ineligible / non-tileable / GMEM-disabled passes always SYSMEM.
    {
        f42::PassOpenInput in{};
        in.gmemEnabled = false;
        CHECK(f42::classifyPassEndToEnd(in, 36u).finalRoute == f42::FinalRoute::kSysmem);
        in.gmemEnabled = true;
        in.planValid = false;
        CHECK(f42::classifyPassEndToEnd(in, 36u).finalRoute == f42::FinalRoute::kSysmem);
        in.planValid = true;
        in.tileable = false;
        CHECK(f42::classifyPassEndToEnd(in, 36u).finalRoute == f42::FinalRoute::kSysmem);
    }
}

static void test_empirical_turbotuner_mode() {
    // When metal_gmem_draws=0, empirical turboTuner_ decides GMEM vs SYSMEM while 1-draw fast-path stays active.
    f42::PassOpenInput in{};
    in.gmemMinDraws = 0u;
    in.turboEnabled = true;
    in.lastDraws = 1u;
    in.autotunerPrefersGmem = true;
    auto res = f42::classifyPassEndToEnd(in, 1u);
    CHECK(res.open.route == f42::PassRoute::kSysmemDirect);
    CHECK(res.finalRoute == f42::FinalRoute::kSysmem);

    in.lastDraws = 36u;
    in.autotunerPrefersGmem = true;
    res = f42::classifyPassEndToEnd(in, 36u);
    CHECK(res.open.route == f42::PassRoute::kGmemDirect);
    CHECK(res.finalRoute == f42::FinalRoute::kGmem);

    in.autotunerPrefersGmem = false;
    res = f42::classifyPassEndToEnd(in, 36u);
    CHECK(res.open.route == f42::PassRoute::kSysmemDirect);
    CHECK(res.finalRoute == f42::FinalRoute::kSysmem);
}

static void test_linear_pitchalign_1080x2400_and_2400x1080() {
    // 1. Portrait 1080x2400 BGRA8 (bpp=4):
    //    - Tight 1080 * 4 = 4320 bytes (4320 % 64 == 32 != 0): NOT 64B-aligned => must trigger CPU copy fallback!
    {
        const auto lay = f42::analyzeImportedLinearSurface(1080u, 2400u, 4u, 4320ull, 0ull, 4320ull * 2400ull);
        CHECK(!lay.valid);
        CHECK(lay.needsCpuCopyFallback);
        CHECK(lay.recommendedPitch64 == 4352ull);
        CHECK(lay.gmemGranulePitchMin == 4352ull);  // alignUp(1080, 16) * 4 = 1088 * 4 = 4352
    }
    //    - 64B-aligned 1080x2400 BGRA8: 4352 = 68*64 = 17*256 => ctz=8, fetchSize=2, pitchAlign=2 (256B), GMEM OK!
    {
        const auto lay = f42::analyzeImportedLinearSurface(1080u, 2400u, 4u, 4352ull, 0ull, 4352ull * 2400ull);
        CHECK(lay.valid);
        CHECK(!lay.needsCpuCopyFallback);
        CHECK(lay.ctzPitch == 8u);
        CHECK(lay.fetchSize == 2u);
        CHECK(lay.pitchAlign == 2u);
        CHECK(lay.alignUnitBytes == 256u);
        CHECK(lay.texConst2PitchAlignBits == 2u);
        CHECK(lay.pitchBytes % lay.alignUnitBytes == 0ull);
        CHECK(lay.gmemGranulePitchOk);
    }
    //    - Odd 64B stride 4416 = 69*64 => ctz=6, fetchSize=0, pitchAlign=0 (64B) — valid zero-copy!
    {
        const auto lay = f42::analyzeImportedLinearSurface(1080u, 2400u, 4u, 4416ull, 0ull, 4416ull * 2400ull);
        CHECK(lay.valid);
        CHECK(!lay.needsCpuCopyFallback);
        CHECK(lay.ctzPitch == 6u);
        CHECK(lay.fetchSize == 0u);
        CHECK(lay.pitchAlign == 0u);
        CHECK(lay.alignUnitBytes == 64u);
        CHECK(lay.gmemGranulePitchOk);
    }
    //    - 128B stride 4480 = 70*64 = 35*128 => ctz=7, fetchSize=1, pitchAlign=1 (128B) — valid zero-copy!
    {
        const auto lay = f42::analyzeImportedLinearSurface(1080u, 2400u, 4u, 4480ull, 0ull, 4480ull * 2400ull);
        CHECK(lay.valid);
        CHECK(lay.ctzPitch == 7u);
        CHECK(lay.fetchSize == 1u);
        CHECK(lay.pitchAlign == 1u);
        CHECK(lay.alignUnitBytes == 128u);
        CHECK(lay.gmemGranulePitchOk);
    }

    // 2. Landscape 2400x1080 BGRA8 (bpp=4):
    //    - Exact 2400 * 4 = 9600 = 150*64 = 75*128 => ctz=7, fetchSize=1, pitchAlign=1 (128B), GMEM OK!
    {
        const auto lay = f42::analyzeImportedLinearSurface(2400u, 1080u, 4u, 9600ull, 0ull, 9600ull * 1080ull);
        CHECK(lay.valid);
        CHECK(!lay.needsCpuCopyFallback);
        CHECK(lay.recommendedPitch64 == 9600ull);
        CHECK(lay.ctzPitch == 7u);
        CHECK(lay.fetchSize == 1u);
        CHECK(lay.pitchAlign == 1u);
        CHECK(lay.alignUnitBytes == 128u);
        CHECK(lay.gmemGranulePitchOk);
    }
    //    - 256B-padded 2400x1080 BGRA8: 9728 = 152*64 = 38*256 = 19*512 => ctz=9, fetchSize=3, pitchAlign=2 (capped at log2(4))!
    {
        const auto lay = f42::analyzeImportedLinearSurface(2400u, 1080u, 4u, 9728ull, 0ull, 9728ull * 1080ull);
        CHECK(lay.valid);
        CHECK(lay.ctzPitch == 9u);
        CHECK(lay.fetchSize == 3u);
        CHECK(lay.pitchAlign == 2u);
        CHECK(lay.alignUnitBytes == 256u);
        CHECK(lay.gmemGranulePitchOk);
    }

    // 3. Portrait & Landscape RGBA16F (bpp=8, log2(bpp)=3):
    //    - 1080 * 8 = 8640 = 135*64 => ctz=6, fetchSize=0, pitchAlign=0 (64B), gmemGranulePitchMin=1088*8=8704
    {
        const auto lay = f42::analyzeImportedLinearSurface(1080u, 2400u, 8u, 8640ull, 0ull, 8640ull * 2400ull);
        CHECK(lay.valid);
        CHECK(lay.ctzPitch == 6u);
        CHECK(lay.fetchSize == 0u);
        CHECK(lay.pitchAlign == 0u);
        CHECK(lay.alignUnitBytes == 64u);
        CHECK(!lay.gmemGranulePitchOk);  // 8640 < 8704 (needs 16-pixel granule padding for GMEM)
    }
    //    - 1088 * 8 = 8704 = 17*512 => ctz=9, fetchSize=3, pitchAlign=3 (512B = 64<<3), GMEM OK!
    {
        const auto lay = f42::analyzeImportedLinearSurface(1080u, 2400u, 8u, 8704ull, 0ull, 8704ull * 2400ull);
        CHECK(lay.valid);
        CHECK(lay.ctzPitch == 9u);
        CHECK(lay.fetchSize == 3u);
        CHECK(lay.pitchAlign == 3u);
        CHECK(lay.alignUnitBytes == 512u);
        CHECK(lay.gmemGranulePitchOk);
    }
    //    - 2400 * 8 = 19200 = 75*256 => ctz=8, fetchSize=2, pitchAlign=2 (256B), GMEM OK!
    {
        const auto lay = f42::analyzeImportedLinearSurface(2400u, 1080u, 8u, 19200ull, 0ull, 19200ull * 1080ull);
        CHECK(lay.valid);
        CHECK(lay.ctzPitch == 8u);
        CHECK(lay.fetchSize == 2u);
        CHECK(lay.pitchAlign == 2u);
        CHECK(lay.alignUnitBytes == 256u);
        CHECK(lay.gmemGranulePitchOk);
    }

    // 4. Non-64B App Library snapshot (4512 bytes = 70*64 + 32): rejected with needsCpuCopyFallback=true!
    {
        const auto lay = f42::analyzeImportedLinearSurface(1128u, 2400u, 4u, 4512ull, 0ull, 4512ull * 2400ull);
        CHECK(!lay.valid);
        CHECK(lay.needsCpuCopyFallback);
        CHECK(lay.recommendedPitch64 == 4544ull);
    }

    // 5. Unaligned offset (32B) and out-of-bounds buffer size: rejected safely!
    {
        const auto badOff = f42::analyzeImportedLinearSurface(1080u, 2400u, 4u, 4352ull, 32ull, 4352ull * 2400ull + 4096ull);
        CHECK(!badOff.valid);
        CHECK(badOff.needsCpuCopyFallback);

        const auto oob = f42::analyzeImportedLinearSurface(1080u, 2400u, 4u, 4352ull, 64ull, 4352ull * 2400ull);
        CHECK(!oob.valid);
        CHECK(!oob.needsCpuCopyFallback);
    }
}

static void test_arbitrary_strides_and_sanitizer() {
    // Exhaustive invariant sweep across all supported bpp {1, 2, 4, 8, 16} and arbitrary strides [0..65536] step 16.
    const uint32_t bpps[] = {1u, 2u, 4u, 8u, 16u};
    for (uint32_t bpp : bpps) {
        const uint32_t maxByBpp = f42::log2Floor32(bpp);
        for (uint64_t stride = 0ull; stride <= 65536ull; stride += 16ull) {
            const bool aligned64 = (stride >= 64ull) && ((stride % 64ull) == 0ull);
            CHECK(f42::isLinearPitch64Aligned(stride) == aligned64);

            const uint32_t fs = f42::computeRawFetchSize(stride);
            const uint32_t pa = f42::computeLinearPitchAlign(stride, bpp);

            if (!aligned64) {
                CHECK(fs == 0u);
                CHECK(pa == 0u);
            } else {
                CHECK(fs <= 15u);
                CHECK(pa <= fs);
                CHECK(pa <= maxByBpp);
                CHECK(pa <= 15u);
                CHECK((stride % (64ull << pa)) == 0ull);
                CHECK((stride % (64ull << fs)) == 0ull);
                // Verify maximality up to maxByBpp: if pa < maxByBpp, then 64 << (pa + 1) MUST NOT divide stride!
                if (pa < maxByBpp && pa < 15u) {
                    CHECK((stride % (64ull << (pa + 1u))) != 0ull);
                }

                // Sanitizer checks: ~0u sentinel -> recomputed pa; over-aligned request -> clamped/recomputed!
                CHECK(f42::sanitizeDescriptorPitchAlign(stride, bpp, ~0u) == pa);
                CHECK(f42::sanitizeDescriptorPitchAlign(stride, bpp, pa) == pa);
                const uint32_t badReq = fs + 1u;
                const uint32_t san = f42::sanitizeDescriptorPitchAlign(stride, bpp, badReq);
                CHECK((stride % (64ull << san)) == 0ull);
                CHECK(san == pa);
            }
        }
    }

    // Large power-of-two stride (1ULL << 26 = 64 MiB): ctz = 26, ctz - 6 = 20 -> clamped to 4-bit field max 15!
    const uint64_t huge = 1ull << 26;
    CHECK(f42::computeRawFetchSize(huge) == 15u);
    CHECK(f42::computeLinearPitchAlign(huge, 16u) == 4u);
    CHECK(f42::sanitizeDescriptorPitchAlign(huge, 4u, 20u) == 2u);
    CHECK(f42::sanitizeDescriptorPitchAlign(huge, 4u, 15u) == 15u);
}

static void test_a640_gen2_lrz_0x1f_safety() {
    // Exhaustive sweep over all 2^5 = 32 combinations of (enable, zTest, write, greater, fastClear).
    for (uint32_t mask = 0u; mask < 32u; mask++) {
        const bool enable = (mask & 1u) != 0u;
        const bool zTest = (mask & 2u) != 0u;
        const bool write = (mask & 4u) != 0u;
        const bool greater = (mask & 8u) != 0u;
        const bool fc = (mask & 16u) != 0u;

        const uint32_t reg = f42::encodeA640Gen2LrzCntl(enable, zTest, write, greater, fc);
        CHECK(f42::isA640Gen2LrzCntlSafe(reg));
        CHECK((reg & ~0x1fu) == 0u);
        CHECK((reg & 0x3fc0u) == 0u);  // ZERO A650+ gen3 bits!

        if (!enable) {
            CHECK(reg == 0u);
        } else {
            CHECK((reg & 0x01u) == 0x01u);
            CHECK(((reg & 0x02u) != 0u) == write);
            CHECK(((reg & 0x04u) != 0u) == greater);
            CHECK(((reg & 0x08u) != 0u) == fc);
            CHECK(((reg & 0x10u) != 0u) == zTest);
        }
    }

    // Any bit outside [4:0] (especially A650+ gen3 DIR / DIR_WRITE / DISABLE_ON_WRONG_DIR / Z_FUNC in 0x3fc0) MUST fail!
    for (uint32_t bit = 5u; bit < 32u; bit++) {
        const uint32_t bad = 0x1fu | (1u << bit);
        CHECK(!f42::isA640Gen2LrzCntlSafe(bad));
    }
    CHECK(!f42::isA640Gen2LrzCntlSafe(0x3fc0u));
}

static void test_rt_ubwc_strictly_off() {
    CHECK(!f42::isRtUbwcPermitted(0));
    CHECK(!f42::isRtUbwcPermitted(1));  // Still strictly OFF until all 5 A640 RT-UBWC blockers are resolved

    // RenderTarget ALWAYS rejected
    CHECK(!f42::isUbwcTargetAllowed(true, false, false, 4u, 0));
    CHECK(!f42::isUbwcTargetAllowed(true, false, false, 8u, 0));
    // IOSurface & CPU-accessible & non-4BPP ALWAYS rejected
    CHECK(!f42::isUbwcTargetAllowed(false, true, false, 4u, 0));
    CHECK(!f42::isUbwcTargetAllowed(false, false, true, 4u, 0));
    CHECK(!f42::isUbwcTargetAllowed(false, false, false, 8u, 0));
    // Read-only GPU-private 4-BPP texture allowed
    CHECK(f42::isUbwcTargetAllowed(false, false, false, 4u, 0));
}

int main() {
    test_constants_and_defaults();
    test_liquid_glass_36_draws_stay_in_gmem();
    test_simple_blits_1_to_11_choose_sysmem();
    test_empirical_turbotuner_mode();
    test_linear_pitchalign_1080x2400_and_2400x1080();
    test_arbitrary_strides_and_sanitizer();
    test_a640_gen2_lrz_0x1f_safety();
    test_rt_ubwc_strictly_off();

    std::printf("F42-07 METAL TEST SUMMARY: %llu PASS, %llu FAIL\n",
                static_cast<unsigned long long>(gPass),
                static_cast<unsigned long long>(gFail));
    return (gFail == 0) ? 0 : 1;
}
