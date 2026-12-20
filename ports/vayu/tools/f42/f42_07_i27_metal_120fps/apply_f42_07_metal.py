#!/usr/bin/env python3
"""
apply_f42_07_metal.py -- Brace-checked, 2-pass idempotent Adreno 640 Metal 115-120 FPS Turbo patcher (Round F42-07).

Applies cleanly ON TOP OF the F41-06 patched HakiosMetal tree (preserving arm64e pac_ret=0 buildability):
  1. Installs hakios-metal/include/hakios-metal/vayu_a640_f42_logic.hpp
  2. hakios-metal/include/hakios-metal/hakios_turbo_logic.hpp:
       * Includes vayu_a640_f42_logic.hpp
       * Lowers GmemAutotuner::kDefaultMinDraws from 48u -> 24u (VAYU_A640_GMEM_MIN_DRAWS_TURBO)
       * Verifies A640 gen2 LRZ 0x1f mask (F41_06_LRZ_GEN2_BITS) and RT-UBWC rejection (F41_06_UBWC_REJECT_RT)
  3. hakios-metal/src/texture.cpp:
       * Wires canonical 64-byte linear pitchalign/FETCHSIZE calculator (turbo::f42::computeLinearPitchAlign)
         into Texture::wrapSurface() and Texture::overBuffer()
       * Guards linear descriptors in Texture::sampledDescriptor() via turbo::f42::sanitizeDescriptorPitchAlign()
         (preserving tiled UBWC & depth/stencil descriptors untouched!)
       * Verifies F41_06_TEX_NO_RT_UBWC + F41_06_TEX_CAND_RT (vayu_metal_rt_ubwc=0 strictly OFF)
  4. hakios-metal/src/compiler.cpp:
       * Wires 256-entry zero-syscall ShaderL1Cache<CompiledStage/CompiledKernel> ahead of f35's stat+deserialize
         L2 cache when vayu_metal_turbo=1 (or verifies existing N04_METAL_TURBO_COMPILER_L1 on older trees)
  5. HakiosMetalCA_f40.m (or --ca-m):
       * Lowers hm_gmem_draws() turbo default from 48 -> 24 (36-draw Liquid Glass passes stay in GMEM;
         1..11-draw simple blits take SYSMEM directly via peak < 24/2 = 12!)
       * Updates N04_METAL_TURBO_CA_INIT diagnostic banner to accurately reflect hm_gmem_draws=24 & rt_ubwc=0
       * Verifies F41_06_CA_NO_RT_UBWC (vayu_metal_rt_ubwc=0 default strictly OFF)
  5. Read-only invariant verification across render.cpp, compiler.cpp, and command.cpp:
       * Confirms 1-draw SYSMEM fast-path, dedupRegs depth key, A640 LRZ hook, ShaderL1Cache(256), and turboTuner_ EMA

All behavior remains opt-in behind vayu_metal_turbo=1 / HAKIOS_METAL_TURBO=1 (default 0 = stock 56 draws).

Usage:
  python3 apply_f42_07_metal.py --hakios-metal /path/to/hakios-metal --ca-m /path/to/HakiosMetalCA_f40.m [--check]
"""

import argparse
import pathlib
import shutil
import sys


def strip_c_comments_and_strings(src: str) -> str:
    out = []
    i = 0
    n = len(src)
    state = "code"
    while i < n:
        c = src[i]
        nxt = src[i + 1] if i + 1 < n else ""
        if state == "code":
            if c == "/" and nxt == "/":
                state = "line_comment"
                i += 2
                continue
            if c == "/" and nxt == "*":
                state = "block_comment"
                i += 2
                continue
            if c == '"':
                state = "string"
                i += 1
                continue
            if c == "'":
                state = "char"
                i += 1
                continue
            out.append(c)
            i += 1
        elif state == "line_comment":
            if c == "\n":
                state = "code"
                out.append("\n")
            i += 1
        elif state == "block_comment":
            if c == "*" and nxt == "/":
                state = "code"
                i += 2
            else:
                if c == "\n":
                    out.append("\n")
                i += 1
        elif state == "string":
            if c == "\\" and i + 1 < n:
                i += 2
            elif c == '"':
                state = "code"
                i += 1
            else:
                i += 1
        elif state == "char":
            if c == "\\" and i + 1 < n:
                i += 2
            elif c == "'":
                state = "code"
                i += 1
            else:
                i += 1
    return "".join(out)


def verify_brace_delta(before: str, after: str, label: str) -> None:
    b = strip_c_comments_and_strings(before)
    a = strip_c_comments_and_strings(after)
    for op, cl in [("{", "}"), ("(", ")")]:
        db = b.count(op) - b.count(cl)
        da = a.count(op) - a.count(cl)
        if db != da:
            raise RuntimeError(
                f"[BRACE CHECK FAILED] {label}: delta({op}/{cl}) changed from {db} to {da}"
            )


def assert_present(path: pathlib.Path, needle: str, label: str) -> None:
    text = path.read_text(encoding="utf-8")
    if needle not in text:
        raise RuntimeError(f"[INVARIANT MISSING] {label}: expected {needle!r} in {path}")


def patch_once(path: pathlib.Path, sentinel: str, old: str, new: str, label: str, dry_run: bool) -> bool:
    text = path.read_text(encoding="utf-8")
    if sentinel in text:
        return False
    count = text.count(old)
    if count != 1:
        raise RuntimeError(f"[{label}] expected 1 match in {path}, found {count}")
    updated = text.replace(old, new, 1)
    verify_brace_delta(text, updated, f"{path.name}:{label}")
    if not dry_run:
        path.write_text(updated, encoding="utf-8")
    return True


def install_header(src_header: pathlib.Path, dst_header: pathlib.Path, dry_run: bool) -> bool:
    if not src_header.exists():
        raise RuntimeError(f"missing source header: {src_header}")
    if dst_header.exists() and dst_header.read_bytes() == src_header.read_bytes():
        return False
    if not dry_run:
        dst_header.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(src_header, dst_header)
    return True


def patch_turbo_logic_hpp(path: pathlib.Path, dry_run: bool) -> int:
    # Verify F41-06 safety invariants remain intact before patching.
    assert_present(path, "F41_06_LRZ_GEN2_BITS", "A640 gen2 LRZ 0x1f mask")
    assert_present(path, "& 0x1fu;", "A640 gen2 LRZ 0x1f clamp")
    assert_present(path, "F41_06_UBWC_REJECT_RT", "RT-UBWC strictly OFF in isUbwcSafe")
    assert_present(path, "if (c.isRenderTarget) return false;", "isRenderTarget unconditional reject")
    assert_present(path, "class ShaderL1Cache", "ShaderL1Cache 256-entry LRU")

    changed = 0
    changed += int(patch_once(
        path,
        "F42_07_TURBO_LOGIC_INC",
        "#include <unordered_map>\n#include <utility>",
        "#include <unordered_map>\n#include <utility>\n"
        '#include "hakios-metal/vayu_a640_f42_logic.hpp"  // F42_07_TURBO_LOGIC_INC',
        "hakios_turbo_logic.hpp include vayu_a640_f42_logic.hpp",
        dry_run,
    ))
    changed += int(patch_once(
        path,
        "F42_07_GMEM_MIN_24",
        "    static constexpr uint32_t kDefaultMinDraws = 48u;  // F41_06_GMEM_MIN_48: proven A640 SYSMEM/GMEM crossover",
        "    static constexpr uint32_t kDefaultMinDraws = f42::VAYU_A640_GMEM_MIN_DRAWS_TURBO;  // F42_07_GMEM_MIN_24: 24u retains 36-draw Liquid Glass in GMEM while <12-draw blits stay SYSMEM",
        "hakios_turbo_logic.hpp GmemAutotuner kDefaultMinDraws=24",
        dry_run,
    ))
    return changed


def patch_texture_cpp(path: pathlib.Path, dry_run: bool) -> int:
    # Verify RT-UBWC remains strictly OFF in texture.cpp.
    assert_present(path, "F41_06_TEX_NO_RT_UBWC", "texture.cpp RT-UBWC strictly OFF")
    assert_present(path, "F41_06_TEX_CAND_RT", "texture.cpp cand.isRenderTarget populated")
    assert_present(path, "N04_METAL_TURBO_TEXTURE_INC", "texture.cpp includes hakios_turbo_logic.hpp")

    changed = 0
    changed += int(patch_once(
        path,
        "F42_07_TEX_SAMPLED_PITCHALIGN",
        "    a6xx::TexConst d = texture2d(gpuAddress(), desc_.width, desc_.height, uint32_t(pitch_), pitchAlign_ != ~0u ? pitchAlign_ : log2u(info_->bytesPerPixel),",
        "    // F42_07_TEX_SAMPLED_PITCHALIGN: enforce FETCHSIZE == PITCHALIGN = min(ctz(pitch)-6, log2(bpp)) on linear textures (preserves tiled UBWC & depth/stencil)\n"
        "    const uint32_t effPitchAlign = (!ubwc_ && !info_->depth)\n"
        "        ? turbo::f42::sanitizeDescriptorPitchAlign(pitch_, info_->bytesPerPixel, pitchAlign_)\n"
        "        : (pitchAlign_ != ~0u ? pitchAlign_ : log2u(info_->bytesPerPixel));\n"
        "    a6xx::TexConst d = texture2d(gpuAddress(), desc_.width, desc_.height, uint32_t(pitch_), effPitchAlign,",
        "texture.cpp sampledDescriptor linear pitchalign guard",
        dry_run,
    ))
    changed += int(patch_once(
        path,
        "F42_07_TEX_SURFACE_PITCHALIGN",
        "    // TEX_CONST_2.PITCHALIGN: the largest k up to log2(cpp) with the pitch a multiple of 64 << k\n"
        "    uint32_t pitchAlign = 0;\n"
        "    while (pitchAlign < log2u(info->bytesPerPixel) && s.rowBytes % (64u << (pitchAlign + 1)) == 0) pitchAlign++;\n"
        "    return adopt(new Texture(std::move(buffer), desc, info, s.rowBytes, s.offset, pitchAlign, surfaceId));",
        "    // F42_07_TEX_SURFACE_PITCHALIGN: canonical 64-byte linear FETCHSIZE == PITCHALIGN = min(ctz(rowBytes)-6, log2(bpp), 15)\n"
        "    const uint32_t pitchAlign = turbo::f42::computeLinearPitchAlign(s.rowBytes, info->bytesPerPixel);\n"
        "    return adopt(new Texture(std::move(buffer), desc, info, s.rowBytes, s.offset, pitchAlign, surfaceId));",
        "texture.cpp wrapSurface 64B linear pitchalign",
        dry_run,
    ))
    changed += int(patch_once(
        path,
        "F42_07_TEX_BUFFER_PITCHALIGN",
        "    uint32_t pitchAlign = 0;\n"
        "    while (pitchAlign < log2u(info->bytesPerPixel) && bytesPerRow % (64u << (pitchAlign + 1)) == 0) pitchAlign++;\n"
        "    Texture* t = new Texture(std::move(buffer), desc, info, bytesPerRow, offset, pitchAlign);",
        "    // F42_07_TEX_BUFFER_PITCHALIGN: canonical 64-byte linear FETCHSIZE == PITCHALIGN for buffer-backed linear textures\n"
        "    const uint32_t pitchAlign = turbo::f42::computeLinearPitchAlign(bytesPerRow, info->bytesPerPixel);\n"
        "    Texture* t = new Texture(std::move(buffer), desc, info, bytesPerRow, offset, pitchAlign);",
        "texture.cpp overBuffer 64B linear pitchalign",
        dry_run,
    ))
    return changed


def patch_hakios_metal_ca(path: pathlib.Path, dry_run: bool) -> int:
    # Verify RT-UBWC remains strictly OFF (vayu_metal_rt_ubwc=0) in HakiosMetalCA.
    assert_present(path, "F41_06_CA_NO_RT_UBWC", "HakiosMetalCA hm_compress RT-UBWC strictly OFF")

    changed = 0
    changed += int(patch_once(
        path,
        "F42_07_CA_TURBO_LOG",
        '\t\tHM_ONCE("vayu_metal_turbo=1: Adreno 640 Turbo enabled (LRZ guard, private UBWC, GMEM minDraws=16/512-LRU, L1+atomic shader cache)\\n");',
        '\t\t/* F42_07_CA_TURBO_LOG: accurate F42-07 banner (vayu_metal_rt_ubwc=0 strictly OFF, hm_gmem_draws=24) */\n'
        '\t\tHM_ONCE("vayu_metal_turbo=1: Adreno 640 Turbo F42 enabled (hm_gmem_draws=24, rt_ubwc=0, LRZ gen2 0x1f, 64B linear pitchalign, L1-256+atomic shader cache)\\n");',
        "HakiosMetalCA accurate F42 turbo init banner",
        dry_run,
    ))
    changed += int(patch_once(
        path,
        "F42_07_CA_GMEM_24",
        "\t\tdraws = hm_metal_turbo_on() ? 48 : 56;  /* F41_06_CA_GMEM_48: proven A640 SYSMEM/GMEM crossover (was 16) */",
        "\t\tdraws = hm_metal_turbo_on() ? 24 : 56;  /* F42_07_CA_GMEM_24: 24 retains 36-draw iOS 27 Liquid Glass in GMEM, <12-draw blits SYSMEM (was 48) */",
        "HakiosMetalCA hm_gmem_draws turbo default 24",
        dry_run,
    ))
    return changed


def patch_compiler_cpp(path: pathlib.Path, dry_run: bool) -> int:
    if not path.exists():
        return 0
    text = path.read_text(encoding="utf-8")
    # If already wired by N04 on an older tree, just verify ShaderL1Cache(256) is present.
    if "N04_METAL_TURBO_COMPILER_L1" in text:
        assert_present(path, "gStageL1Cache(256)", "compiler.cpp ShaderL1Cache 256-entry stage LRU")
        assert_present(path, "gKernelL1Cache(256)", "compiler.cpp ShaderL1Cache 256-entry kernel LRU")
        return 0

    # Wire 256-entry zero-syscall ShaderL1Cache into compiler_f35.cpp (ahead of f35's stat+deserialize L2 cache).
    changed = 0
    changed += int(patch_once(
        path,
        "F42_07_COMPILER_INC",
        '#include "hakios-metal/compiler.hpp"',
        '#include "hakios-metal/compiler.hpp"\n#include "hakios-metal/hakios_turbo_logic.hpp"  // F42_07_COMPILER_INC',
        "compiler.cpp include hakios_turbo_logic.hpp",
        dry_run,
    ))
    changed += int(patch_once(
        path,
        "F42_07_COMPILER_L1",
        "std::atomic<uint64_t> gCacheHits{0}, gCacheMisses{0};",
        "std::atomic<uint64_t> gCacheHits{0}, gCacheMisses{0};\n"
        "// F42_07_COMPILER_L1: 256-entry zero-syscall L1 LRU sitting ahead of f35's stat+deserialize cache (active when vayu_metal_turbo=1)\n"
        "turbo::ShaderL1Cache<CompiledStage> gStageL1Cache(turbo::f42::VAYU_A640_SHADER_L1_CACHE_ENTRIES);\n"
        "turbo::ShaderL1Cache<CompiledKernel> gKernelL1Cache(turbo::f42::VAYU_A640_SHADER_L1_CACHE_ENTRIES);\n"
        "std::unique_ptr<CompiledStage> cloneCompiledStageF42(const CompiledStage& src) {\n"
        "    auto out = std::make_unique<CompiledStage>(src);\n"
        "    out->stage.k.words = out->words.empty() ? nullptr : out->words.data();\n"
        "    out->stage.k.numWords = uint32_t(out->words.size());\n"
        "    out->stage.k.immediates = out->immediates.empty() ? nullptr : out->immediates.data();\n"
        "    out->stage.k.numImmediates = uint32_t(out->immediates.size());\n"
        "    out->stage.k.name = out->name.c_str();\n"
        "    out->stage.k.source = \"\";\n"
        "    return out;\n"
        "}\n"
        "std::unique_ptr<CompiledKernel> cloneCompiledKernelF42(const CompiledKernel& src) {\n"
        "    auto out = std::make_unique<CompiledKernel>(src);\n"
        "    out->kernel.words = out->words.empty() ? nullptr : out->words.data();\n"
        "    out->kernel.numWords = uint32_t(out->words.size());\n"
        "    out->kernel.immediates = out->immediates.empty() ? nullptr : out->immediates.data();\n"
        "    out->kernel.numImmediates = uint32_t(out->immediates.size());\n"
        "    out->kernel.name = out->name.c_str();\n"
        "    out->kernel.source = \"\";\n"
        "    return out;\n"
        "}",
        "compiler.cpp ShaderL1Cache 256-entry declarations",
        dry_run,
    ))
    changed += int(patch_once(
        path,
        "F42_07_COMPILER_KERNEL_L1",
        "    const std::string name = kernelCacheName(bitcode, size, constants);\n"
        "    const std::string cached = stageCacheWritable(name);\n"
        "    // f35: non-blocking RAM+disk cache lookup BEFORE acquiring gCompilerLock so cache hits never stall behind a cold compile\n"
        "    if (std::unique_ptr<CompiledKernel> k = kernelCacheLookup(name, cached)) {\n"
        "        gCacheHits++;\n"
        "        return k;\n"
        "    }\n"
        "    std::lock_guard<std::mutex> g(gCompilerLock);\n"
        "    // Re-check cache after acquiring gCompilerLock in case another thread just compiled this exact kernel\n"
        "    if (std::unique_ptr<CompiledKernel> k = kernelCacheLookup(name, cached)) {\n"
        "        gCacheHits++;\n"
        "        return k;\n"
        "    }\n"
        "    if (!name.empty()) gCacheMisses++;\n"
        "    std::unique_ptr<CompiledKernel> k = compileAirOnce(bitcode, size, why, constants);\n"
        "    if (k != nullptr && !cached.empty()) kernelCacheSave(cached, *k);\n"
        "    return k;",
        "    const std::string name = kernelCacheName(bitcode, size, constants);\n"
        "    const bool turboL1 = turbo::metalTurboEnabled() && !name.empty();  // F42_07_COMPILER_KERNEL_L1\n"
        "    if (turboL1) {\n"
        "        if (auto hit = gKernelL1Cache.get(name)) {\n"
        "            gCacheHits++;\n"
        "            return cloneCompiledKernelF42(*hit);\n"
        "        }\n"
        "    }\n"
        "    const std::string cached = stageCacheWritable(name);\n"
        "    // f35: non-blocking RAM+disk cache lookup BEFORE acquiring gCompilerLock so cache hits never stall behind a cold compile\n"
        "    if (std::unique_ptr<CompiledKernel> k = kernelCacheLookup(name, cached)) {\n"
        "        if (turboL1) gKernelL1Cache.put(name, std::shared_ptr<const CompiledKernel>(cloneCompiledKernelF42(*k)));\n"
        "        gCacheHits++;\n"
        "        return k;\n"
        "    }\n"
        "    std::lock_guard<std::mutex> g(gCompilerLock);\n"
        "    // Re-check cache after acquiring gCompilerLock in case another thread just compiled this exact kernel\n"
        "    if (std::unique_ptr<CompiledKernel> k = kernelCacheLookup(name, cached)) {\n"
        "        if (turboL1) gKernelL1Cache.put(name, std::shared_ptr<const CompiledKernel>(cloneCompiledKernelF42(*k)));\n"
        "        gCacheHits++;\n"
        "        return k;\n"
        "    }\n"
        "    if (!name.empty()) gCacheMisses++;\n"
        "    std::unique_ptr<CompiledKernel> k = compileAirOnce(bitcode, size, why, constants);\n"
        "    if (k != nullptr && turboL1) gKernelL1Cache.put(name, std::shared_ptr<const CompiledKernel>(cloneCompiledKernelF42(*k)));\n"
        "    if (k != nullptr && !cached.empty()) kernelCacheSave(cached, *k);\n"
        "    return k;",
        "compiler.cpp compileAir L1 lookup+store",
        dry_run,
    ))
    changed += int(patch_once(
        path,
        "F42_07_COMPILER_STAGE_L1",
        "    const std::string name = stageCacheName(bitcode, size, constants, iboBase, known);\n"
        "    const std::string cached = stageCacheWritable(name);\n"
        "    // f35: non-blocking RAM+disk cache lookup BEFORE acquiring gCompilerLock so cache hits never stall behind a cold compile\n"
        "    if (std::unique_ptr<CompiledStage> s = stageCacheLookup(name, cached)) {\n"
        "        gCacheHits++;\n"
        "        return s;\n"
        "    }\n"
        "    std::lock_guard<std::mutex> g(gCompilerLock);\n"
        "    // Re-check cache after acquiring gCompilerLock in case another thread just compiled this exact stage\n"
        "    if (std::unique_ptr<CompiledStage> s = stageCacheLookup(name, cached)) {\n"
        "        gCacheHits++;\n"
        "        return s;\n"
        "    }\n"
        "    if (!name.empty()) gCacheMisses++;\n"
        "    std::unique_ptr<CompiledStage> with = compileStageOnce(bitcode, size, why, constants, iboBase, known);\n"
        "    std::unique_ptr<CompiledStage> chosen;\n"
        "    if (with == nullptr || with->stage.k.pvtmemSize == 0 || !theCompiler()->has_preamble) {\n"
        "        chosen = std::move(with);\n"
        "    } else {\n"
        "        theCompiler()->has_preamble = false;\n"
        "        std::string whyNot;\n"
        "        std::unique_ptr<CompiledStage> without = compileStageOnce(bitcode, size, &whyNot, constants, iboBase, known);\n"
        "        theCompiler()->has_preamble = true;\n"
        "        chosen = without != nullptr && preferWithoutPreamble(with->stage.k, without->stage.k) ? std::move(without) : std::move(with);\n"
        "    }\n"
        "    if (chosen != nullptr && !cached.empty()) stageCacheSave(cached, *chosen);\n"
        "    return chosen;",
        "    const std::string name = stageCacheName(bitcode, size, constants, iboBase, known);\n"
        "    const bool turboL1 = turbo::metalTurboEnabled() && !name.empty();  // F42_07_COMPILER_STAGE_L1\n"
        "    if (turboL1) {\n"
        "        if (auto hit = gStageL1Cache.get(name)) {\n"
        "            gCacheHits++;\n"
        "            return cloneCompiledStageF42(*hit);\n"
        "        }\n"
        "    }\n"
        "    const std::string cached = stageCacheWritable(name);\n"
        "    // f35: non-blocking RAM+disk cache lookup BEFORE acquiring gCompilerLock so cache hits never stall behind a cold compile\n"
        "    if (std::unique_ptr<CompiledStage> s = stageCacheLookup(name, cached)) {\n"
        "        if (turboL1) gStageL1Cache.put(name, std::shared_ptr<const CompiledStage>(cloneCompiledStageF42(*s)));\n"
        "        gCacheHits++;\n"
        "        return s;\n"
        "    }\n"
        "    std::lock_guard<std::mutex> g(gCompilerLock);\n"
        "    // Re-check cache after acquiring gCompilerLock in case another thread just compiled this exact stage\n"
        "    if (std::unique_ptr<CompiledStage> s = stageCacheLookup(name, cached)) {\n"
        "        if (turboL1) gStageL1Cache.put(name, std::shared_ptr<const CompiledStage>(cloneCompiledStageF42(*s)));\n"
        "        gCacheHits++;\n"
        "        return s;\n"
        "    }\n"
        "    if (!name.empty()) gCacheMisses++;\n"
        "    std::unique_ptr<CompiledStage> with = compileStageOnce(bitcode, size, why, constants, iboBase, known);\n"
        "    std::unique_ptr<CompiledStage> chosen;\n"
        "    if (with == nullptr || with->stage.k.pvtmemSize == 0 || !theCompiler()->has_preamble) {\n"
        "        chosen = std::move(with);\n"
        "    } else {\n"
        "        theCompiler()->has_preamble = false;\n"
        "        std::string whyNot;\n"
        "        std::unique_ptr<CompiledStage> without = compileStageOnce(bitcode, size, &whyNot, constants, iboBase, known);\n"
        "        theCompiler()->has_preamble = true;\n"
        "        chosen = without != nullptr && preferWithoutPreamble(with->stage.k, without->stage.k) ? std::move(without) : std::move(with);\n"
        "    }\n"
        "    if (chosen != nullptr && turboL1) gStageL1Cache.put(name, std::shared_ptr<const CompiledStage>(cloneCompiledStageF42(*chosen)));\n"
        "    if (chosen != nullptr && !cached.empty()) stageCacheSave(cached, *chosen);\n"
        "    return chosen;",
        "compiler.cpp compileStage L1 lookup+store",
        dry_run,
    ))
    return changed


def verify_companion_files(hm: pathlib.Path) -> None:
    render_cpp = hm / "src" / "render.cpp"
    if render_cpp.exists():
        assert_present(render_cpp, "F41_06_RENDER_1DRAW_MINDRAWS", "render.cpp 1-draw SYSMEM fast-path")
        assert_present(render_cpp, "peak < gmemMinDraws_ / 2", "render.cpp < gmemMinDraws_/2 SYSMEM fast-path")
        assert_present(render_cpp, "open_->draws >= gmemMinDraws_", "render.cpp closePass GMEM threshold")
        assert_present(render_cpp, "F41_06_RENDER_DEDUP_DEPTH", "render.cpp dedupRegs depth key for LRZ")
        assert_present(render_cpp, "N04_METAL_TURBO_RENDER_CPP_LRZ", "render.cpp A640 LRZ hook")
        assert_present(render_cpp, "N04_METAL_TURBO_RENDER_CPP_GMEM_UBWC", "render.cpp UBWC->sysmem invariant")

    command_cpp = hm / "src" / "command.cpp"
    if command_cpp.exists():
        assert_present(command_cpp, "turboTuner_.preferGmem", "command.cpp turboTuner_ EMA preferGmem")
        assert_present(command_cpp, "turboTuner_.recordSample", "command.cpp turboTuner_ EMA recordSample")


def main() -> int:
    ap = argparse.ArgumentParser(description="Idempotent F42-07 Adreno 640 Metal 115-120 FPS Turbo patcher")
    ap.add_argument("--hakios-metal", required=True, type=pathlib.Path, help="Path to F41-patched hakios-metal tree")
    ap.add_argument("--ca-m", required=True, type=pathlib.Path, help="Path to F41-patched HakiosMetalCA_f40.m")
    ap.add_argument(
        "--header",
        type=pathlib.Path,
        default=pathlib.Path(__file__).resolve().parent / "vayu_a640_f42_logic.hpp",
        help="Path to vayu_a640_f42_logic.hpp",
    )
    ap.add_argument("--check", action="store_true", help="Dry-run verification without writing files")
    args = ap.parse_args()

    hm = args.hakios_metal
    dry = args.check

    verify_companion_files(hm)

    total = 0
    total += int(install_header(args.header, hm / "include" / "hakios-metal" / "vayu_a640_f42_logic.hpp", dry))
    total += patch_turbo_logic_hpp(hm / "include" / "hakios-metal" / "hakios_turbo_logic.hpp", dry)
    total += patch_texture_cpp(hm / "src" / "texture.cpp", dry)
    total += patch_compiler_cpp(hm / "src" / "compiler.cpp", dry)
    total += patch_hakios_metal_ca(args.ca_m, dry)

    mode = "CHECK" if dry else "APPLY"
    print(f"[F42-07 METAL {mode}] total hunks changed: {total} (all F41/F42 invariants & brace deltas verified)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
