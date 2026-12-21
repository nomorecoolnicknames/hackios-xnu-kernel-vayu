// vayu_metal_wb_f43_logic.hpp -- Pure C++17 zero-WC-read shadow writeback logic (Round F43-08)
//
// Eliminates the "9 written back in 5211 ms" (~579 ms/surface) WC-RAM shadow writeback stall in HakiosMetal:
//   1. Zero-WC-read diff merge (64B/16B/4B/1B hierarchy): compares cached `now` vs cached `base`,
//      NEVER issues a CPU load from `surface` (kIOMapWriteCombineCache).
//   2. Pointer dedup ring (WriteBackDedupRing): deduplicates shadow writebacks per CommandBuffer
//      by canonical root object, core `hakios_metal_texture*`, and `(IOSurfaceRef, plane)`.
//   3. Generation-based dirty-flag & 64-bit content hash tracker (ShadowDirtyTracker): skips clean
//      surfaces in O(1) and skips unchanged frames without even acquiring IOSurfaceLock.
//   4. Streaming WC-RAM row reader (readWcRowStreaming / readWcRectStreaming) for Texture::read():
//      uses ARMv8 non-temporal 64B burst loads (`ldnp`, zero PAC instructions, preserves pac_ret=0)
//      and L1-cache-resident strip sizing (`computeStripBlockRows`) to eliminate double copies.
//
// Opt-in gate: default OFF (0). Enabled by `vayu_metal_wb_fast=1` or umbrella `vayu_i27_f43=1`
// (overrideable via `vayu_metal_wb_fast=0` or env `HAKIOS_METAL_WB_FAST=0/1`).
//
// Shared by hakios-metal (`texture.cpp`) and host ASan+UBSan C++17 tests (`test_f43_08.cpp`).
//
// SPDX-License-Identifier: MIT
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>

#if (defined(__ARM_NEON) || defined(__aarch64__)) && !defined(VAYU_METAL_WB_FORCE_PORTABLE)
#include <arm_neon.h>
#endif

namespace vayu::metal_wb {

// --- Opt-in boot-arg & env gate (default OFF = 0) -------------------------------------------------------------------

namespace detail {

inline bool isSpace(char c) noexcept {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

// Last-occurrence lookup matching XNU PE_parse_boot_argn semantics with strict token boundaries.
inline bool lookupBootArgInt(const char* args, const char* key, int& outVal) noexcept {
    if (args == nullptr || key == nullptr || key[0] == '\0') {
        return false;
    }
    const size_t klen = std::strlen(key);
    bool found = false;
    const char* p = args;
    while ((p = std::strstr(p, key)) != nullptr) {
        const bool leftOk = (p == args) || isSpace(p[-1]);
        if (leftOk && p[klen] == '=') {
            const char* val = p + klen + 1;
            if (val[0] != '\0' && !isSpace(val[0])) {
                outVal = std::atoi(val);
                found = true;
            }
        }
        p += klen;
    }
    return found;
}

inline uint64_t loadU64(const uint8_t* p) noexcept {
    uint64_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

inline uint32_t loadU32(const uint8_t* p) noexcept {
    uint32_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

inline uint64_t splitmix64(uint64_t x) noexcept {
    x += 0x9e3779b97f4a7c15ull;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ull;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebull;
    return x ^ (x >> 31);
}

// Returns true iff every byte in the 4-byte word differs between a and b.
inline bool all4BytesDiffer(uint32_t a, uint32_t b) noexcept {
    const uint32_t diff = a ^ b;
    return ((diff & 0x000000ffu) != 0u) && ((diff & 0x0000ff00u) != 0u) &&
           ((diff & 0x00ff0000u) != 0u) && ((diff & 0xff000000u) != 0u);
}

// Returns true iff every byte in the 8-byte word differs between a and b.
inline bool all8BytesDiffer(uint64_t a, uint64_t b) noexcept {
    const uint64_t diff = a ^ b;
    // Detect whether any byte lane in `diff` is zero (SWAR haszero(diff)):
    // ((diff - 0x0101...) & ~diff & 0x8080...) == 0 iff no lane is 0x00.
    constexpr uint64_t kLo = 0x0101010101010101ull;
    constexpr uint64_t kHi = 0x8080808080808080ull;
    return (((diff - kLo) & ~diff) & kHi) == 0ull;
}

}  // namespace detail

// Pure parser for boot-args + optional env override.
// Default: false.
// Priority:
//   1. Non-empty envOverride ("0" -> false, non-zero -> true)
//   2. Explicit boot-arg `vayu_metal_wb_fast=<N>` (overrides umbrella even if 0)
//   3. Umbrella boot-arg `vayu_i27_f43=<N>`
inline bool parseWbFastBootArgs(const char* bootArgs, const char* envOverride = nullptr) noexcept {
    if (envOverride != nullptr && envOverride[0] != '\0') {
        return std::atoi(envOverride) != 0;
    }
    int val = 0;
    if (detail::lookupBootArgInt(bootArgs, "vayu_metal_wb_fast", val)) {
        return val != 0;
    }
    if (detail::lookupBootArgInt(bootArgs, "vayu_i27_f43", val)) {
        return val != 0;
    }
    return false;
}

// Runtime check inside libhakios-metal (`texture.cpp`), populated by HakiosMetalCA_f40.m via setenv().
inline bool metalWbFastEnabled() noexcept {
    const char* env = std::getenv("HAKIOS_METAL_WB_FAST");
    return env != nullptr && env[0] != '\0' && std::atoi(env) != 0;
}

// --- 1. Zero-WC-Read Diff Merge (NEVER reads `surface`!) ------------------------------------------------------------

// Write-only sink over a raw WC-RAM surface pointer.
// Intentionally exposes NO read methods so any accidental load from `surface` is a compile error.
struct RawSurfaceSink {
    uint8_t* basePtr;

    inline void write64(size_t offset, const uint8_t* src) noexcept {
#if (defined(__ARM_NEON) || defined(__aarch64__)) && !defined(VAYU_METAL_WB_FORCE_PORTABLE)
        uint8x16_t v0 = vld1q_u8(src + 0);
        uint8x16_t v1 = vld1q_u8(src + 16);
        uint8x16_t v2 = vld1q_u8(src + 32);
        uint8x16_t v3 = vld1q_u8(src + 48);
        vst1q_u8(basePtr + offset + 0, v0);
        vst1q_u8(basePtr + offset + 16, v1);
        vst1q_u8(basePtr + offset + 32, v2);
        vst1q_u8(basePtr + offset + 48, v3);
#else
        std::memcpy(basePtr + offset, src, 64);
#endif
    }

    inline void write16(size_t offset, const uint8_t* src) noexcept {
#if (defined(__ARM_NEON) || defined(__aarch64__)) && !defined(VAYU_METAL_WB_FORCE_PORTABLE)
        vst1q_u8(basePtr + offset, vld1q_u8(src));
#else
        std::memcpy(basePtr + offset, src, 16);
#endif
    }

    inline void write4(size_t offset, const uint8_t* src) noexcept {
        std::memcpy(basePtr + offset, src, 4);
    }

    inline void write1(size_t offset, uint8_t value) noexcept {
        basePtr[offset] = value;
    }

    inline void writeSpan(size_t offset, const uint8_t* src, size_t len) noexcept {
        size_t i = 0;
        for (; i + 64 <= len; i += 64) {
            write64(offset + i, src + i);
        }
        for (; i + 16 <= len; i += 16) {
            write16(offset + i, src + i);
        }
        if (i < len) {
            std::memcpy(basePtr + offset + i, src + i, len - i);
        }
    }
};

// Writes only bytes/chunks that changed between cached `now` and cached `base` into `sink` (WC-RAM).
// GUARANTEED: ZERO reads from `sink` / `surface` in every branch (unchanged, full-64B, full-16B, partial-16B, tail).
// Returns total bytes written to `sink`.
template <typename WriteSink>
inline size_t mergeDiffZeroWcReadSink(WriteSink& sink, size_t dstOffset, const uint8_t* now, const uint8_t* base,
                                      size_t bytes) noexcept {
    if (bytes == 0 || now == nullptr || base == nullptr) {
        return 0;
    }

    size_t written = 0;
    size_t i = 0;

    auto emitPartial16 = [&](size_t off) noexcept {
        for (size_t lane = 0; lane < 16; lane += 4) {
            const uint32_t nw = detail::loadU32(now + off + lane);
            const uint32_t bw = detail::loadU32(base + off + lane);
            if (nw == bw) {
                continue;
            }
            if (detail::all4BytesDiffer(nw, bw)) {
                sink.write4(dstOffset + off + lane, now + off + lane);
                written += 4;
            } else {
                for (size_t k = 0; k < 4; ++k) {
                    const size_t p = off + lane + k;
                    if (now[p] != base[p]) {
                        sink.write1(dstOffset + p, now[p]);
                        written += 1;
                    }
                }
            }
        }
    };

#if (defined(__ARM_NEON) || defined(__aarch64__)) && !defined(VAYU_METAL_WB_FORCE_PORTABLE)
    // 64-byte cacheline outer loop (reads ONLY cached `now` and cached `base`).
    for (; i + 64 <= bytes; i += 64) {
        const uint8x16_t n0 = vld1q_u8(now + i + 0);
        const uint8x16_t b0 = vld1q_u8(base + i + 0);
        const uint8x16_t d0 = veorq_u8(n0, b0);

        const uint8x16_t n1 = vld1q_u8(now + i + 16);
        const uint8x16_t b1 = vld1q_u8(base + i + 16);
        const uint8x16_t d1 = veorq_u8(n1, b1);

        const uint8x16_t n2 = vld1q_u8(now + i + 32);
        const uint8x16_t b2 = vld1q_u8(base + i + 32);
        const uint8x16_t d2 = veorq_u8(n2, b2);

        const uint8x16_t n3 = vld1q_u8(now + i + 48);
        const uint8x16_t b3 = vld1q_u8(base + i + 48);
        const uint8x16_t d3 = veorq_u8(n3, b3);

        const uint8x16_t any = vorrq_u8(vorrq_u8(d0, d1), vorrq_u8(d2, d3));
        if (vmaxvq_u8(any) == 0) {
            continue;  // Entire 64B line unchanged: 0 WC reads, 0 WC writes.
        }

        const uint8x16_t eq0 = vceqq_u8(n0, b0);
        const uint8x16_t eq1 = vceqq_u8(n1, b1);
        const uint8x16_t eq2 = vceqq_u8(n2, b2);
        const uint8x16_t eq3 = vceqq_u8(n3, b3);
        const uint8x16_t anyEq = vorrq_u8(vorrq_u8(eq0, eq1), vorrq_u8(eq2, eq3));
        if (vmaxvq_u8(anyEq) == 0) {
            // All 64 bytes differ: single sequential 64B WC burst, 0 reads from surface.
            sink.write64(dstOffset + i, now + i);
            written += 64;
            continue;
        }

        const uint8x16_t diffs[4] = {d0, d1, d2, d3};
        const uint8x16_t eqs[4] = {eq0, eq1, eq2, eq3};
        for (size_t q = 0; q < 4; ++q) {
            if (vmaxvq_u8(diffs[q]) == 0) {
                continue;
            }
            const size_t off = i + q * 16;
            if (vmaxvq_u8(eqs[q]) == 0) {
                sink.write16(dstOffset + off, now + off);
                written += 16;
            } else {
                emitPartial16(off);
            }
        }
    }

    for (; i + 16 <= bytes; i += 16) {
        const uint8x16_t n = vld1q_u8(now + i);
        const uint8x16_t b = vld1q_u8(base + i);
        const uint8x16_t d = veorq_u8(n, b);
        if (vmaxvq_u8(d) == 0) {
            continue;
        }
        if (vmaxvq_u8(vceqq_u8(n, b)) == 0) {
            sink.write16(dstOffset + i, now + i);
            written += 16;
        } else {
            emitPartial16(i);
        }
    }
#else
    // Portable C++17 64B -> 16B -> 4B -> 1B zero-surface-read diff merge (strict-aliasing & UBSan clean).
    for (; i + 64 <= bytes; i += 64) {
        uint64_t anyDiff = 0;
        bool all64Diff = true;
        for (size_t w = 0; w < 8; ++w) {
            const uint64_t nw = detail::loadU64(now + i + w * 8);
            const uint64_t bw = detail::loadU64(base + i + w * 8);
            anyDiff |= (nw ^ bw);
            if (all64Diff && !detail::all8BytesDiffer(nw, bw)) {
                all64Diff = false;
            }
        }
        if (anyDiff == 0) {
            continue;  // Entire 64B line unchanged: 0 WC reads, 0 WC writes.
        }
        if (all64Diff) {
            sink.write64(dstOffset + i, now + i);
            written += 64;
            continue;
        }
        for (size_t q = 0; q < 4; ++q) {
            const size_t off = i + q * 16;
            const uint64_t nLo = detail::loadU64(now + off);
            const uint64_t bLo = detail::loadU64(base + off);
            const uint64_t nHi = detail::loadU64(now + off + 8);
            const uint64_t bHi = detail::loadU64(base + off + 8);
            if (((nLo ^ bLo) | (nHi ^ bHi)) == 0) {
                continue;
            }
            if (detail::all8BytesDiffer(nLo, bLo) && detail::all8BytesDiffer(nHi, bHi)) {
                sink.write16(dstOffset + off, now + off);
                written += 16;
            } else {
                emitPartial16(off);
            }
        }
    }

    for (; i + 16 <= bytes; i += 16) {
        const uint64_t nLo = detail::loadU64(now + i);
        const uint64_t bLo = detail::loadU64(base + i);
        const uint64_t nHi = detail::loadU64(now + i + 8);
        const uint64_t bHi = detail::loadU64(base + i + 8);
        if (((nLo ^ bLo) | (nHi ^ bHi)) == 0) {
            continue;
        }
        if (detail::all8BytesDiffer(nLo, bLo) && detail::all8BytesDiffer(nHi, bHi)) {
            sink.write16(dstOffset + i, now + i);
            written += 16;
        } else {
            emitPartial16(i);
        }
    }
#endif

    for (; i < bytes; ++i) {
        if (now[i] != base[i]) {
            sink.write1(dstOffset + i, now[i]);
            written += 1;
        }
    }
    return written;
}

inline size_t mergeDiffZeroWcRead(uint8_t* surface, const uint8_t* now, const uint8_t* base, size_t bytes) noexcept {
    if (surface == nullptr) {
        return 0;
    }
    RawSurfaceSink sink{surface};
    return mergeDiffZeroWcReadSink(sink, 0, now, base, bytes);
}

struct RowDiffStats {
    size_t rowsChecked = 0;
    size_t rowsChanged = 0;
    size_t bytesWritten = 0;
};

// Row-strided zero-WC-read diff merge over activeRowBytes only (never touches row padding!).
template <typename WriteSink>
inline RowDiffStats mergeDiffRowsZeroWcReadSink(WriteSink& sink, size_t surfaceRowBytes, const uint8_t* now,
                                                size_t nowRowBytes, uint8_t* base, size_t baseRowBytes,
                                                size_t activeRowBytes, size_t rows, bool updateBaseInPlace) noexcept {
    RowDiffStats stats{};
    if (now == nullptr || base == nullptr || activeRowBytes == 0 || rows == 0) {
        return stats;
    }
    for (size_t r = 0; r < rows; ++r) {
        const uint8_t* nowRow = now + r * nowRowBytes;
        uint8_t* baseRow = base + r * baseRowBytes;
        stats.rowsChecked++;
        if (std::memcmp(nowRow, baseRow, activeRowBytes) == 0) {
            continue;
        }
        const size_t w = mergeDiffZeroWcReadSink(sink, r * surfaceRowBytes, nowRow, baseRow, activeRowBytes);
        if (w > 0) {
            stats.rowsChanged++;
            stats.bytesWritten += w;
        }
        if (updateBaseInPlace) {
            std::memcpy(baseRow, nowRow, activeRowBytes);
        }
    }
    return stats;
}

inline RowDiffStats mergeDiffRowsZeroWcRead(uint8_t* surface, size_t surfaceRowBytes, const uint8_t* now,
                                            size_t nowRowBytes, uint8_t* base, size_t baseRowBytes,
                                            size_t activeRowBytes, size_t rows, bool updateBaseInPlace) noexcept {
    if (surface == nullptr) {
        return RowDiffStats{};
    }
    RawSurfaceSink sink{surface};
    return mergeDiffRowsZeroWcReadSink(sink, surfaceRowBytes, now, nowRowBytes, base, baseRowBytes, activeRowBytes, rows,
                                       updateBaseInPlace);
}

// Full active-row write to WC-RAM with ZERO reads from `surface` and ZERO padding-byte clobbering.
template <typename WriteSink>
inline size_t writeWcRowsNoReadSink(WriteSink& sink, size_t surfaceRowBytes, const uint8_t* now, size_t nowRowBytes,
                                    size_t activeRowBytes, size_t rows) noexcept {
    if (now == nullptr || activeRowBytes == 0 || rows == 0) {
        return 0;
    }
    if (rows > 1 && surfaceRowBytes == activeRowBytes && nowRowBytes == activeRowBytes) {
        const size_t total = activeRowBytes * rows;
        sink.writeSpan(0, now, total);
        return total;
    }
    size_t written = 0;
    for (size_t r = 0; r < rows; ++r) {
        sink.writeSpan(r * surfaceRowBytes, now + r * nowRowBytes, activeRowBytes);
        written += activeRowBytes;
    }
    return written;
}

inline size_t writeWcRowsNoRead(uint8_t* surface, size_t surfaceRowBytes, const uint8_t* now, size_t nowRowBytes,
                                size_t activeRowBytes, size_t rows) noexcept {
    if (surface == nullptr) {
        return 0;
    }
    RawSurfaceSink sink{surface};
    return writeWcRowsNoReadSink(sink, surfaceRowBytes, now, nowRowBytes, activeRowBytes, rows);
}

// --- 2. Streaming WC-RAM Row Read for Texture::read() (texture.cpp:743) ---------------------------------------------

// Reads `bytes` from Write-Combined GPU memory `wcSrc` into cached RAM `dst`.
// On AArch64: aligns `wcSrc` to 16B, then issues ARMv8.0-A non-temporal 64B burst loads (`ldnp`, zero PAC)
// to maximize bus burst efficiency and avoid L1/L2 cache thrashing.
inline void readWcRowStreaming(uint8_t* dst, const uint8_t* wcSrc, size_t bytes) noexcept {
    if (bytes == 0 || dst == nullptr || wcSrc == nullptr) {
        return;
    }
#if defined(__aarch64__) && !defined(VAYU_METAL_WB_FORCE_PORTABLE)
    size_t i = 0;
    // Align wcSrc to 16 bytes for optimal 64B burst ldnp transactions.
    const uintptr_t misalign = reinterpret_cast<uintptr_t>(wcSrc) & 15u;
    if (misalign != 0u) {
        const size_t lead = std::min<size_t>(16u - static_cast<size_t>(misalign), bytes);
        std::memcpy(dst, wcSrc, lead);
        i += lead;
    }
    for (; i + 64 <= bytes; i += 64) {
        const uint8_t* s = wcSrc + i;
        uint8x16_t v0, v1, v2, v3;
        __asm__ volatile(
            "ldnp %q0, %q1, [%4, #0]\n\t"
            "ldnp %q2, %q3, [%4, #32]\n\t"
            : "=w"(v0), "=w"(v1), "=w"(v2), "=w"(v3)
            : "r"(s)
            : "memory");
        vst1q_u8(dst + i + 0, v0);
        vst1q_u8(dst + i + 16, v1);
        vst1q_u8(dst + i + 32, v2);
        vst1q_u8(dst + i + 48, v3);
    }
    for (; i + 16 <= bytes; i += 16) {
        vst1q_u8(dst + i, vld1q_u8(wcSrc + i));
    }
    if (i < bytes) {
        std::memcpy(dst + i, wcSrc + i, bytes - i);
    }
#else
    std::memcpy(dst, wcSrc, bytes);
#endif
}

inline void readWcRectStreaming(uint8_t* dst, uint64_t dstRowBytes, const uint8_t* wcSrc, uint64_t srcPitch,
                                uint64_t activeRowBytes, uint32_t rowCount) noexcept {
    if (rowCount == 0 || activeRowBytes == 0 || dst == nullptr || wcSrc == nullptr) {
        return;
    }
    // Single uninterrupted burst when rows are densely packed in both source and destination.
    if (rowCount > 1 && dstRowBytes == activeRowBytes && srcPitch == activeRowBytes) {
        readWcRowStreaming(dst, wcSrc, static_cast<size_t>(activeRowBytes * rowCount));
        return;
    }
    for (uint32_t r = 0; r < rowCount; ++r) {
        readWcRowStreaming(dst + uint64_t(r) * dstRowBytes, wcSrc + uint64_t(r) * srcPitch,
                           static_cast<size_t>(activeRowBytes));
    }
}

// Computes L1-cache-resident strip height in block-rows (default target: 32 KB).
inline size_t computeStripBlockRows(size_t activeRowBytes, size_t activeRows, size_t targetL1Bytes = 32768u) noexcept {
    if (activeRows == 0) {
        return 0;
    }
    if (activeRowBytes == 0 || activeRowBytes >= targetL1Bytes) {
        return 1;
    }
    const size_t fit = targetL1Bytes / activeRowBytes;
    return std::max<size_t>(1, std::min<size_t>(fit, activeRows));
}

// --- 3. Fast 64-bit Content Hash & Cached Row Equality --------------------------------------------------------------

inline constexpr uint64_t kHashSeed = 0xcbf29ce484222325ull;

inline uint64_t hash64Init() noexcept {
    return kHashSeed;
}

inline uint64_t hash64Update(uint64_t h, const uint8_t* data, size_t len) noexcept {
    if (data == nullptr || len == 0) {
        return h;
    }
    constexpr uint64_t kMul = 0x100000001b3ull;
    size_t i = 0;
    for (; i + 8 <= len; i += 8) {
        const uint64_t w = detail::loadU64(data + i);
        h ^= w;
        h *= kMul;
        h ^= (h >> 33);
    }
    if (i < len) {
        uint64_t tail = 0;
        std::memcpy(&tail, data + i, len - i);
        h ^= tail ^ (static_cast<uint64_t>(len - i) << 56);
        h *= kMul;
    }
    return h;
}

inline uint64_t hash64Finalize(uint64_t h, size_t totalBytes) noexcept {
    return detail::splitmix64(h ^ static_cast<uint64_t>(totalBytes));
}

inline uint64_t hash64Rect(const uint8_t* data, size_t rowBytes, size_t activeRowBytes, size_t rows) noexcept {
    uint64_t h = hash64Init();
    if (data == nullptr || activeRowBytes == 0 || rows == 0) {
        return hash64Finalize(h, 0);
    }
    for (size_t r = 0; r < rows; ++r) {
        h = hash64Update(h, data + r * rowBytes, activeRowBytes);
    }
    return hash64Finalize(h, activeRowBytes * rows);
}

inline bool rowsEqual(const uint8_t* a, size_t aRowBytes, const uint8_t* b, size_t bRowBytes, size_t activeRowBytes,
                      size_t rows) noexcept {
    if (activeRowBytes == 0 || rows == 0) {
        return true;
    }
    if (a == nullptr || b == nullptr) {
        return false;
    }
    for (size_t r = 0; r < rows; ++r) {
        if (std::memcmp(a + r * aRowBytes, b + r * bRowBytes, activeRowBytes) != 0) {
            return false;
        }
    }
    return true;
}

// --- 4. CommandBuffer Pointer Dedup Ring ----------------------------------------------------------------------------

enum class DedupInsertResult : uint8_t {
    kInserted = 0,
    kDuplicateSkipped = 1,
    kUpdatedExisting = 2,
    kOverflow = 3,
};

struct WriteBackEntry {
    void* texObj = nullptr;             // Canonical root HakiosMetalTexture*
    const void* coreTexture = nullptr;  // Underlying hakios_metal_texture*
    const void* surface = nullptr;      // Backing IOSurfaceRef
    uint32_t plane = 0;                 // IOSurface plane index
    uint64_t expectedGen = 0;           // Write generation recorded at encode time
};

// Fixed-capacity inline pointer-equality dedup ring for per-CommandBuffer shadow writebacks.
// Deduplicates by:
//   - canonical root `texObj` pointer equality, OR
//   - underlying `coreTexture` pointer equality (catches views/aliases), OR
//   - `(surface, plane)` pointer+plane equality (latest writer wins, still <= 1 writeback per CB).
template <size_t Capacity = 64>
class WriteBackDedupRing {
public:
    static_assert(Capacity > 0, "Capacity must be positive");

    DedupInsertResult insert(void* texObj, const void* coreTexture, const void* surface, uint32_t plane,
                             uint64_t expectedGen = 0) noexcept {
        if (texObj == nullptr && coreTexture == nullptr && surface == nullptr) {
            return DedupInsertResult::kDuplicateSkipped;
        }

        // First pass: exact texObj or coreTexture match -> pure duplicate.
        for (size_t i = 0; i < count_; ++i) {
            WriteBackEntry& e = entries_[i];
            if ((texObj != nullptr && e.texObj == texObj) ||
                (coreTexture != nullptr && e.coreTexture == coreTexture)) {
                if (expectedGen > e.expectedGen) {
                    e.expectedGen = expectedGen;
                }
                dedupSkips_++;
                return DedupInsertResult::kDuplicateSkipped;
            }
        }

        // Second pass: same (IOSurfaceRef, plane) via a different wrapper -> update to latest writer.
        if (surface != nullptr) {
            for (size_t i = 0; i < count_; ++i) {
                WriteBackEntry& e = entries_[i];
                if (e.surface == surface && e.plane == plane) {
                    e.texObj = texObj;
                    e.coreTexture = coreTexture;
                    if (expectedGen > e.expectedGen) {
                        e.expectedGen = expectedGen;
                    }
                    dedupSkips_++;
                    return DedupInsertResult::kUpdatedExisting;
                }
            }
        }

        if (count_ >= Capacity) {
            return DedupInsertResult::kOverflow;
        }
        entries_[count_++] = WriteBackEntry{texObj, coreTexture, surface, plane, expectedGen};
        return DedupInsertResult::kInserted;
    }

    void clear() noexcept {
        count_ = 0;
        dedupSkips_ = 0;
    }

    size_t size() const noexcept { return count_; }
    constexpr size_t capacity() const noexcept { return Capacity; }
    size_t dedupSkips() const noexcept { return dedupSkips_; }

    const WriteBackEntry& operator[](size_t index) const noexcept { return entries_[index]; }

private:
    std::array<WriteBackEntry, Capacity> entries_{};
    size_t count_ = 0;
    size_t dedupSkips_ = 0;
};

// --- 5. Dirty-Flag & Generation Tracker (Pipelined-CB Safe) ---------------------------------------------------------

struct ShadowDirtyTracker {
    uint64_t writeGen = 0;
    uint64_t flushedGen = 0;
    uint64_t lastHash = 0;
    bool hashValid = false;
    bool baseValid = false;

    uint64_t skipCleanCount = 0;
    uint64_t skipUnchangedHashCount = 0;
    uint64_t diffWriteCount = 0;
    uint64_t fullWriteCount = 0;

    uint64_t markDirty() noexcept {
        return ++writeGen;
    }

    bool isDirty() const noexcept {
        return writeGen != flushedGen;
    }

    // If expectedGen > 0, checks whether that CB's recorded write generation has not yet been flushed.
    // Handles multiple pipelined CommandBuffers in flight without losing CB2's writeback when CB1 completes.
    bool needsWriteback(uint64_t expectedGen = 0) const noexcept {
        if (expectedGen > 0) {
            return flushedGen < expectedGen;
        }
        return writeGen != flushedGen;
    }

    void onRefreshedFromSurface(uint64_t baseHash, bool hasBase) noexcept {
        flushedGen = writeGen;
        baseValid = hasBase;
        lastHash = baseHash;
        hashValid = hasBase;
    }

    void onSkippedClean() noexcept {
        skipCleanCount++;
    }

    void onSkippedUnchangedContent(uint64_t targetGen, uint64_t contentHash) noexcept {
        if (targetGen > flushedGen) {
            flushedGen = targetGen;
        }
        lastHash = contentHash;
        hashValid = true;
        skipUnchangedHashCount++;
    }

    void onWrittenBack(uint64_t targetGen, uint64_t contentHash, bool usedDiff, bool hasBase) noexcept {
        if (targetGen > flushedGen) {
            flushedGen = targetGen;
        }
        lastHash = contentHash;
        hashValid = true;
        baseValid = hasBase;
        if (usedDiff) {
            diffWriteCount++;
        } else {
            fullWriteCount++;
        }
    }

    void invalidateBase() noexcept {
        baseValid = false;
        hashValid = false;
    }
};

// --- 6. End-to-End L1-Strip Zero-WC-Read WriteBack Pipeline ---------------------------------------------------------

struct FastWriteBackResult {
    bool skippedClean = false;
    bool skippedUnchanged = false;
    bool surfaceLocked = false;
    bool usedDiff = false;
    size_t stripsRead = 0;
    size_t rowsChanged = 0;
    size_t bytesWritten = 0;
    uint64_t contentHash = 0;
};

// Executes the complete F43-08 shadow writeback pipeline:
//   1. Dirty/generation check -> O(1) skip if clean (0 Texture::read, 0 IOSurfaceLock, 0 WC traffic).
//   2. L1-cache-resident strip read (`readStripFn(startRow, stripRows, stripBuf)`).
//   3. Rolling 64-bit hash + cached diff against `shadowBase`.
//   4. Lazy `lockSurfaceFn()` ONLY on first dirty row (unchanged frames NEVER lock IOSurface!).
//   5. Zero-WC-read `mergeDiffZeroWcReadSink` / `writeWcRowsNoReadSink` + in-place `shadowBase` update.
//   6. `unlockSurfaceFn()` only if locked; updates `tracker`.
template <typename ReadStripFn, typename LockSurfaceFn, typename UnlockSurfaceFn, typename WriteSink>
inline FastWriteBackResult executeFastWriteBack(ShadowDirtyTracker& tracker, uint64_t expectedGen, bool fullRT,
                                                bool seedCurrent, size_t activeRowBytes, size_t activeRows,
                                                size_t surfaceRowBytes, uint8_t* shadowBase, size_t shadowBaseBytes,
                                                uint8_t* stripScratch, size_t stripScratchBytes, WriteSink& sink,
                                                ReadStripFn&& readStripFn, LockSurfaceFn&& lockSurfaceFn,
                                                UnlockSurfaceFn&& unlockSurfaceFn) noexcept {
    FastWriteBackResult res{};
    if (activeRowBytes == 0 || activeRows == 0 || surfaceRowBytes < activeRowBytes) {
        return res;
    }
    if (!tracker.needsWriteback(expectedGen)) {
        tracker.onSkippedClean();
        res.skippedClean = true;
        return res;
    }

    const uint64_t targetGen = (expectedGen > 0) ? expectedGen : tracker.writeGen;
    const size_t totalBaseNeeded = surfaceRowBytes * activeRows;
    const bool hasBaseMem = (shadowBase != nullptr && shadowBaseBytes >= totalBaseNeeded);
    const bool canDiff = hasBaseMem && tracker.baseValid && (!fullRT || seedCurrent);

    size_t stripRows = computeStripBlockRows(activeRowBytes, activeRows);
    const size_t maxFitScratch = (stripScratch != nullptr && activeRowBytes > 0) ? (stripScratchBytes / activeRowBytes) : 0;
    if (maxFitScratch == 0) {
        return res;
    }
    if (stripRows > maxFitScratch) {
        stripRows = maxFitScratch;
    }

    bool locked = false;
    uint64_t h = hash64Init();

    for (size_t r0 = 0; r0 < activeRows; r0 += stripRows) {
        const size_t cnt = std::min<size_t>(stripRows, activeRows - r0);
        if (!readStripFn(r0, cnt, stripScratch)) {
            if (locked) {
                unlockSurfaceFn();
            }
            return res;
        }
        res.stripsRead++;

        for (size_t k = 0; k < cnt; ++k) {
            const size_t r = r0 + k;
            const uint8_t* srcRow = stripScratch + k * activeRowBytes;
            h = hash64Update(h, srcRow, activeRowBytes);

            if (canDiff) {
                uint8_t* baseRow = shadowBase + r * surfaceRowBytes;
                if (std::memcmp(srcRow, baseRow, activeRowBytes) == 0) {
                    continue;
                }
                if (!locked) {
                    if (!lockSurfaceFn()) {
                        return res;
                    }
                    locked = true;
                }
                const size_t w = mergeDiffZeroWcReadSink(sink, r * surfaceRowBytes, srcRow, baseRow, activeRowBytes);
                if (w > 0) {
                    res.rowsChanged++;
                    res.bytesWritten += w;
                }
                std::memcpy(baseRow, srcRow, activeRowBytes);
            } else {
                if (!locked) {
                    if (!lockSurfaceFn()) {
                        return res;
                    }
                    locked = true;
                }
                sink.writeSpan(r * surfaceRowBytes, srcRow, activeRowBytes);
                res.rowsChanged++;
                res.bytesWritten += activeRowBytes;
                if (hasBaseMem) {
                    std::memcpy(shadowBase + r * surfaceRowBytes, srcRow, activeRowBytes);
                }
            }
        }
    }

    const uint64_t finalHash = hash64Finalize(h, activeRowBytes * activeRows);
    res.contentHash = finalHash;
    res.surfaceLocked = locked;
    res.usedDiff = canDiff;

    if (locked) {
        unlockSurfaceFn();
        tracker.onWrittenBack(targetGen, finalHash, canDiff, hasBaseMem);
    } else {
        res.skippedUnchanged = true;
        tracker.onSkippedUnchangedContent(targetGen, finalHash);
    }
    return res;
}

}  // namespace vayu::metal_wb
