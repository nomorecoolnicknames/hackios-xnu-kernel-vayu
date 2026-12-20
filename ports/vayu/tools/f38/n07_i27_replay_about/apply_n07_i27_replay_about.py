#!/usr/bin/env python3
"""Idempotent Round f38 patcher for iOS 27 Metal planar NV12, ReplayKit, Prefs27 About, and UI cleanliness.

Applies strictly opt-in (default=0) patches behind `vayu_i27_f38=1` + individual flags:
  - metal_plugin: Texture::wrapSurfacePlane + hakios_metal_texture_new_iosurface_plane
  - i27_metal/HakiosMetalCA.m:
      * vayu_metal27_planar=1|2: writable/readable NV12 ('420f'/'420v') & 10-bit bi-planar plane 0/1
        textures with plane-aware shadow + zero-alloc GPU->CPU readback on commit/completion
      * vayu_metal27_ui_clean=1: Blit encoder & MSAA resolve shadow sync, BT.2020 YCbCr wallpaper
        matrix + plane-0 bounds clamping, descriptor swizzle support + packed swizzleKey
  - i27_ul/f33/vayu_preboot.c:
      * vayu_replay_dirs=1: ensures /private/var/mobile/Library/ReplayKit & DCIM/100APPLE (0755, 501:501)
  - i27_ul/f38/: stages vayu_metal27_planar_logic.h, vayu_replay_policy_f38.h, vayu_replay_enc.f38.m,
                 vayu_prefs27_f38_logic.h, vayu_libprefs27.f38.m

SAFETY: refuses to touch `/home/vlad/brawl2/f38-work/ctx` (read-only context).
"""

import argparse
import os
import shutil
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
FORBIDDEN_CTX = Path("/home/vlad/brawl2/f38-work/ctx").resolve()


def find_rel(root: Path, candidates):
    for rel in candidates:
        p = root / rel
        if p.is_file():
            return p
    raise FileNotFoundError(f"None of {candidates} found under {root}")


def apply_hunk(path: Path, marker: str, target: str, replacement: str, label: str) -> str:
    text = path.read_text(encoding="utf-8")
    if marker in text:
        return f"SKIP (already applied): {label}"
    count = text.count(target)
    if count != 1:
        raise RuntimeError(f"[{label}] expected target once in {path}, found {count}")
    new_text = text.replace(target, replacement, 1)
    tmp = path.with_suffix(path.suffix + ".n07tmp")
    tmp.write_text(new_text, encoding="utf-8")
    os.replace(tmp, path)
    return f"APPLIED: {label}"


def patch_metal_plugin(root: Path):
    logs = []
    tex_hpp = find_rel(root, [
        "metal_plugin/mnt/rb3/hakios-spill/vayu-modern/components/metal/include/hakios-metal/texture.hpp",
        "metal_plugin/include/hakios-metal/texture.hpp",
        "include/hakios-metal/texture.hpp",
    ])
    c_hdr = find_rel(root, [
        "metal_plugin/mnt/rb3/hakios-spill/vayu-modern/components/metal/include/hakios-metal/hakios_metal.h",
        "metal_plugin/include/hakios-metal/hakios_metal.h",
        "include/hakios-metal/hakios_metal.h",
    ])
    tex_cpp = find_rel(root, [
        "metal_plugin/mnt/rb3/hakios-spill/vayu-modern/components/metal/src/texture.cpp",
        "metal_plugin/src/texture.cpp",
        "src/texture.cpp",
    ])
    c_api = find_rel(root, [
        "metal_plugin/mnt/rb3/hakios-spill/vayu-modern/components/metal/src/c_api.cpp",
        "metal_plugin/src/c_api.cpp",
        "src/c_api.cpp",
    ])

    # 1. texture.hpp: declare Texture::wrapSurfacePlane
    logs.append(apply_hunk(
        tex_hpp,
        "N07_I27_F38_WRAP_SURFACE_PLANE",
        """    static std::shared_ptr<Texture> wrapSurface(Gpu& gpu, uint32_t surfaceId, const TextureDesc& desc, std::string* why,
                                                const SurfacePlane* chroma = nullptr);""",
        """    static std::shared_ptr<Texture> wrapSurface(Gpu& gpu, uint32_t surfaceId, const TextureDesc& desc, std::string* why,
                                                const SurfacePlane* chroma = nullptr);
    /* N07_I27_F38_WRAP_SURFACE_PLANE: direct single-plane wrap for bi-planar '420f'/'420v'/'x420' IOSurface (plane 0/1) */
    static std::shared_ptr<Texture> wrapSurfacePlane(Gpu& gpu, uint32_t surfaceId, uint32_t plane, const TextureDesc& desc,
                                                     uint64_t planeOffset, uint32_t planeRowBytes, uint32_t planeWidth,
                                                     uint32_t planeHeight, std::string* why);""",
        "texture.hpp: declare wrapSurfacePlane",
    ))

    # 2. hakios_metal.h: declare hakios_metal_texture_new_iosurface_plane
    logs.append(apply_hunk(
        c_hdr,
        "N07_I27_F38_NEW_IOSURFACE_PLANE",
        """hakios_metal_texture *hakios_metal_texture_new_iosurface2(hakios_metal_device *device, unsigned surface_id, unsigned plane,
    unsigned pixel_format, unsigned width, unsigned height, unsigned usage, uint64_t chroma_offset, unsigned chroma_row_bytes);""",
        """hakios_metal_texture *hakios_metal_texture_new_iosurface2(hakios_metal_device *device, unsigned surface_id, unsigned plane,
    unsigned pixel_format, unsigned width, unsigned height, unsigned usage, uint64_t chroma_offset, unsigned chroma_row_bytes);
/* N07_I27_F38_NEW_IOSURFACE_PLANE: single plane (0 or 1) of a bi-planar '420f'/'420v'/'x420' IOSurface (R8Unorm/RG8Unorm, readable or writable) */
hakios_metal_texture *hakios_metal_texture_new_iosurface_plane(hakios_metal_device *device, unsigned surface_id, unsigned plane,
    unsigned pixel_format, unsigned width, unsigned height, unsigned usage, uint64_t plane_offset, unsigned plane_row_bytes,
    unsigned plane_width, unsigned plane_height);""",
        "hakios_metal.h: declare hakios_metal_texture_new_iosurface_plane",
    ))

    # 3. texture.cpp: implement Texture::wrapSurfacePlane
    logs.append(apply_hunk(
        tex_cpp,
        "N07_I27_F38_WRAP_SURFACE_PLANE_IMPL",
        """    std::shared_ptr<Texture> t = adopt(new Texture(std::move(buffer), desc, info, s.rowBytes, s.offset, 0));
    t->chroma_ = *chroma;
    return t;
}""",
        """    std::shared_ptr<Texture> t = adopt(new Texture(std::move(buffer), desc, info, s.rowBytes, s.offset, 0));
    t->chroma_ = *chroma;
    return t;
}

/* N07_I27_F38_WRAP_SURFACE_PLANE_IMPL: wrap one plane (0=Y R8Unorm, 1=UV RG8Unorm) of a bi-planar IOSurface directly on GPU */
std::shared_ptr<Texture> Texture::wrapSurfacePlane(Gpu& gpu, uint32_t surfaceId, uint32_t plane, const TextureDesc& desc,
                                                   uint64_t planeOffset, uint32_t planeRowBytes, uint32_t planeWidth,
                                                   uint32_t planeHeight, std::string* why) {
    const FormatInfo* info = formatInfo(desc.format);
    if (info == nullptr || desc.type != TextureType::k2D || info->depth || info->twoPlane || info->blockW > 1) {
        refuse(why, "a planar texture over IOSurface " + n(surfaceId) + " plane " + n(plane) +
                        ": a 2D uncompressed colour format (R8Unorm/RG8Unorm/R16Unorm/RG16Unorm) is required");
        return nullptr;
    }
    if ((desc.usage & ~(kTextureUsageRead | kTextureUsageWrite | kTextureUsageRenderTarget)) != 0) {
        refuse(why, "texture usage " + n(desc.usage) + " has unsupported bits");
        return nullptr;
    }
    SurfaceInfo s;
    std::shared_ptr<Buffer> buffer = surfaceBuffer(gpu, surfaceId, &s, why);
    if (buffer == nullptr) {
        return nullptr;
    }
    const std::string name = "IOSurface " + n(surfaceId);
    const uint32_t f420 = 0x34323066u, v420 = 0x34323076u, x420 = 0x78343230u, xf20 = 0x78663230u, p420 = 0x70343230u;
    const bool is8 = (s.pixelFormat == f420 || s.pixelFormat == v420);
    const bool is10 = (s.pixelFormat == x420 || s.pixelFormat == xf20 || s.pixelFormat == p420);
    if (s.planes != 2 || plane >= 2 || (!is8 && !is10)) {
        refuse(why, name + " (planes=" + n(s.planes) + ", fourcc=" + n(s.pixelFormat) + "): not a 2-plane '420f'/'420v'/'x420' surface");
        return nullptr;
    }
    const uint32_t expectBpp = is8 ? (plane == 0 ? 1u : 2u) : (plane == 0 ? 2u : 4u);
    if (info->bytesPerPixel != expectBpp) {
        refuse(why, name + " plane " + n(plane) + " expects " + n(expectBpp) + " B/px, got " + info->name);
        return nullptr;
    }
    const uint32_t pw = planeWidth != 0 ? planeWidth : (plane == 0 ? s.width : (s.width + 1) / 2);
    const uint32_t ph = planeHeight != 0 ? planeHeight : (plane == 0 ? s.height : (s.height + 1) / 2);
    if (desc.width == 0 || desc.height == 0 || desc.width > pw || desc.height > ph) {
        refuse(why, "a " + n(desc.width) + " x " + n(desc.height) + " texture exceeds " + name + " plane " + n(plane) + " (" + n(pw) + " x " + n(ph) + ")");
        return nullptr;
    }
    const uint64_t gpuOff = uint64_t(s.offset) + planeOffset;
    const uint64_t rowMin = uint64_t(desc.width) * info->bytesPerPixel;
    if (planeRowBytes % 64 != 0 || gpuOff % 64 != 0 || uint64_t(planeRowBytes) < rowMin ||
        gpuOff > s.size || uint64_t(planeRowBytes) * desc.height > s.size - gpuOff) {
        refuse(why, name + " plane " + n(plane) + " (off=" + n(gpuOff) + ", rowBytes=" + n(planeRowBytes) + ", size=" + n(s.size) +
                        "): requires 64-byte aligned offset and pitch fitting inside the surface");
        return nullptr;
    }
    uint32_t pitchAlign = 0;
    while (pitchAlign < log2u(info->bytesPerPixel) && planeRowBytes % (64u << (pitchAlign + 1)) == 0) pitchAlign++;
    return adopt(new Texture(std::move(buffer), desc, info, planeRowBytes, gpuOff, pitchAlign, surfaceId));
}""",
        "texture.cpp: implement Texture::wrapSurfacePlane",
    ))

    # 4. c_api.cpp: implement hakios_metal_texture_new_iosurface_plane
    logs.append(apply_hunk(
        c_api,
        "N07_I27_F38_C_API_IOSURFACE_PLANE",
        """hakios_metal_texture* hakios_metal_texture_new_iosurface2(hakios_metal_device* d, unsigned surfaceId, unsigned plane, unsigned pixelFormat, unsigned width,
                                                          unsigned height, unsigned usage, uint64_t chromaOffset, unsigned chromaRowBytes) {
    const Texture::SurfacePlane chroma{chromaOffset, chromaRowBytes};
    return textureOverSurface(d, surfaceId, plane, pixelFormat, width, height, usage, &chroma);
}""",
        """hakios_metal_texture* hakios_metal_texture_new_iosurface2(hakios_metal_device* d, unsigned surfaceId, unsigned plane, unsigned pixelFormat, unsigned width,
                                                          unsigned height, unsigned usage, uint64_t chromaOffset, unsigned chromaRowBytes) {
    const Texture::SurfacePlane chroma{chromaOffset, chromaRowBytes};
    return textureOverSurface(d, surfaceId, plane, pixelFormat, width, height, usage, &chroma);
}

/* N07_I27_F38_C_API_IOSURFACE_PLANE */
hakios_metal_texture* hakios_metal_texture_new_iosurface_plane(hakios_metal_device* d, unsigned surfaceId, unsigned plane, unsigned pixelFormat, unsigned width,
                                                               unsigned height, unsigned usage, uint64_t planeOffset, unsigned planeRowBytes,
                                                               unsigned planeWidth, unsigned planeHeight) {
    TextureDesc desc;
    desc.format = PixelFormat(pixelFormat);
    desc.width = width;
    desc.height = height;
    desc.usage = usage;
    std::string why;
    std::shared_ptr<Texture> t = Texture::wrapSurfacePlane(*d->gpu, surfaceId, plane, desc, planeOffset, planeRowBytes, planeWidth, planeHeight, &why);
    if (t == nullptr) {
        failed(why);
        return nullptr;
    }
    auto* r = new hakios_metal_texture;
    r->texture = std::move(t);
    return r;
}""",
        "c_api.cpp: implement hakios_metal_texture_new_iosurface_plane",
    ))
    return logs


def patch_hakios_metal_ca(root: Path):
    logs = []
    ca_m = find_rel(root, [
        "i27_metal/mnt/rb3/hakios-spill/i27-f12/ul/userland/src/HakiosMetalCA.m",
        "i27_metal/src/HakiosMetalCA.m",
        "src/HakiosMetalCA.m",
    ])

    # 1. Boot-arg helpers for vayu_i27_f38=1 + vayu_metal27_planar=1|2 + vayu_metal27_ui_clean=1
    logs.append(apply_hunk(
        ca_m,
        "N07_I27_F38_BOOTARGS",
        """/* Matches kernel sweet_surface_ev27(): default 0 (baseline); active only with vayu27=1 and vayu_surface_ev27=1/vayu_apps27_fix=1. */""",
        """/* N07_I27_F38_BOOTARGS: strictly opt-in (=0 default) Round f38 iOS 27 Metal switches */
static int
hm_boot_arg_int(const char *args, const char *key)
{
	const size_t klen = strlen(key);
	const char *p = args;

	while ((p = strstr(p, key)) != NULL) {
		if ((p == args || p[-1] == ' ' || p[-1] == '\\t') && p[klen] == '=') {
			return atoi(p + klen + 1);
		}
		p += klen;
	}
	return 0;
}

static int
hm_i27_f38_planar_mode(void)
{
	static int cached = -1;
	int v = __atomic_load_n(&cached, __ATOMIC_ACQUIRE);

	if (v >= 0) {
		return v;
	}
	char args[HM_ARGS_SIZE] = "";
	size_t size = sizeof(args) - 1;
	int mode = 0;

	if (hm_bootargs(args, &size) == 0 && hm_boot_arg_nonzero(args, "vayu_i27_f38")) {
		int p = hm_boot_arg_int(args, "vayu_metal27_planar");
		if (p > 0) {
			mode = p >= 2 ? 2 : 1;
		}
	}
	__atomic_store_n(&cached, mode, __ATOMIC_RELEASE);
	return mode;
}

static bool
hm_i27_f38_ui_clean_on(void)
{
	static int cached = -1;
	int v = __atomic_load_n(&cached, __ATOMIC_ACQUIRE);

	if (v >= 0) {
		return v != 0;
	}
	char args[HM_ARGS_SIZE] = "";
	size_t size = sizeof(args) - 1;
	bool on = false;

	if (hm_bootargs(args, &size) == 0 && hm_boot_arg_nonzero(args, "vayu_i27_f38")) {
		on = hm_boot_arg_nonzero(args, "vayu_metal27_ui_clean");
	}
	__atomic_store_n(&cached, on ? 1 : 0, __ATOMIC_RELEASE);
	return on;
}

/* Matches kernel sweet_surface_ev27(): default 0 (baseline); active only with vayu27=1 and vayu_surface_ev27=1/vayu_apps27_fix=1. */""",
        "HakiosMetalCA.m: f38 opt-in boot-arg gates",
    ))

    # 2. HakiosMetalTexture ivars + method declarations
    logs.append(apply_hunk(
        ca_m,
        "N07_I27_F38_TEX_IVARS",
        """	BOOL _shadow;                       /* the rows are a copy of _iosurface's, refreshed when its seed moves (see below) */
	uint32_t _shadowSeed;
	uint8_t *_shadowBase;               /* ... and, for a copy something writes, the surface's rows as the copy last took them */""",
        """	BOOL _shadow;                       /* the rows are a copy of _iosurface's, refreshed when its seed moves (see below) */
	BOOL _planarShadow;                 /* N07_I27_F38_TEX_IVARS: bi-planar NV12/10-bit plane shadow (zero-alloc direct row writeback) */
	uint32_t _shadowSeed;
	uint8_t *_shadowBase;               /* ... and, for a copy something writes, the surface's rows as the copy last took them */""",
        "HakiosMetalCA.m: _planarShadow ivar",
    ))

    logs.append(apply_hunk(
        ca_m,
        "N07_I27_F38_TEX_DECLS",
        """- (void)hakiosShadow:(IOSurfaceRef)surface;
- (BOOL)hakiosIsShadow;""",
        """- (void)hakiosShadow:(IOSurfaceRef)surface;
- (void)hakiosShadow:(IOSurfaceRef)surface plane:(NSUInteger)plane; /* N07_I27_F38_TEX_DECLS */
- (BOOL)hakiosIsPlanarShadow;
- (void)hakiosApplySwizzle:(MTLTextureSwizzleChannels)swizzle;
- (BOOL)hakiosIsShadow;""",
        "HakiosMetalCA.m: planar shadow + swizzle declarations",
    ))

    # 3. newTextureWithDescriptor: support non-identity descriptor swizzle behind vayu_metal27_ui_clean=1
    logs.append(apply_hunk(
        ca_m,
        "N07_I27_F38_DESC_SWIZZLE",
        """	swizzle = [descriptor swizzle];
	if (swizzle.red != MTLTextureSwizzleRed || swizzle.green != MTLTextureSwizzleGreen || swizzle.blue != MTLTextureSwizzleBlue ||
	    swizzle.alpha != MTLTextureSwizzleAlpha) {
		return hm_refuse_texture([NSString stringWithFormat:@"a swizzle of (%u %u %u %u); only the identity (red 2, green 3, blue 4, "
							    "alpha 5) is served: the descriptor's own swizzle field carries the format's channel "
							    "order", swizzle.red, swizzle.green, swizzle.blue, swizzle.alpha]);
	}""",
        """	swizzle = [descriptor swizzle];
	const BOOL nonIdentitySwizzle = (swizzle.red != MTLTextureSwizzleRed || swizzle.green != MTLTextureSwizzleGreen ||
					 swizzle.blue != MTLTextureSwizzleBlue || swizzle.alpha != MTLTextureSwizzleAlpha);
	/* N07_I27_F38_DESC_SWIZZLE: allow descriptor swizzle (SF Symbols / Liquid Glass masks) behind vayu_metal27_ui_clean=1 */
	if (nonIdentitySwizzle && !hm_i27_f38_ui_clean_on()) {
		return hm_refuse_texture([NSString stringWithFormat:@"a swizzle of (%u %u %u %u); only the identity (red 2, green 3, blue 4, "
							    "alpha 5) is served: the descriptor's own swizzle field carries the format's channel "
							    "order", swizzle.red, swizzle.green, swizzle.blue, swizzle.alpha]);
	}""",
        "HakiosMetalCA.m: descriptor swizzle gate",
    ))

    logs.append(apply_hunk(
        ca_m,
        "N07_I27_F38_DESC_SWIZZLE_APPLY",
        """	hm_note_format(descriptor, NULL, 0);
	return [[HakiosMetalTexture alloc] initWithHakiosDevice:self texture:texture descriptor:descriptor usage:usage];
}""",
        """	hm_note_format(descriptor, NULL, 0);
	/* N07_I27_F38_DESC_SWIZZLE_APPLY */
	HakiosMetalTexture *resultTex = [[HakiosMetalTexture alloc] initWithHakiosDevice:self texture:texture descriptor:descriptor usage:usage];
	if (resultTex != nil && nonIdentitySwizzle) {
		[resultTex hakiosApplySwizzle:swizzle];
	}
	return resultTex;
}""",
        "HakiosMetalCA.m: apply descriptor swizzle on created texture",
    ))

    # 4. newTextureWithDescriptor:iosurface:plane: bi-planar NV12 ('420f'/'420v') & 10-bit writable/readable planes
    logs.append(apply_hunk(
        ca_m,
        "N07_I27_F38_PLANAR_IOSURFACE",
        """	} else {
		/* A surface is drawn into whatever usage its texture was asked with: CoreAnimation renders a material's""",
        """	} else if (hm_i27_f38_planar_mode() != 0 && IOSurfaceGetPlaneCount(surface) == 2 && plane < 2 &&
		   (IOSurfaceGetPixelFormat(surface) == 0x34323066u || IOSurfaceGetPixelFormat(surface) == 0x34323076u ||
		    IOSurfaceGetPixelFormat(surface) == 0x78343230u || IOSurfaceGetPixelFormat(surface) == 0x78663230u ||
		    IOSurfaceGetPixelFormat(surface) == 0x70343230u)) {
		/* N07_I27_F38_PLANAR_IOSURFACE: bi-planar NV12 ('420f'/'420v') & 10-bit plane 0 (R8Unorm) / plane 1 (RG8Unorm)
		 * for replayd Control Center recording & planar compute/render passes (opt-in: vayu_i27_f38=1 vayu_metal27_planar=1|2). */
		const OSType fourcc = IOSurfaceGetPixelFormat(surface);
		const BOOL is8 = (fourcc == 0x34323066u || fourcc == 0x34323076u);
		const size_t pw = IOSurfaceGetWidthOfPlane(surface, plane);
		const size_t ph = IOSurfaceGetHeightOfPlane(surface, plane);
		const size_t prow = IOSurfaceGetBytesPerRowOfPlane(surface, plane);
		const NSUInteger dw = [descriptor width], dh = [descriptor height];
		const MTLPixelFormat pf = [descriptor pixelFormat];
		const BOOL fmtOk = is8
		    ? (plane == 0 ? (pf == MTLPixelFormatR8Unorm || pf == MTLPixelFormatR8Uint || pf == MTLPixelFormatR8Snorm || pf == MTLPixelFormatA8Unorm)
				  : (pf == MTLPixelFormatRG8Unorm || pf == MTLPixelFormatRG8Uint || pf == MTLPixelFormatRG8Snorm))
		    : (plane == 0 ? (pf == MTLPixelFormatR16Unorm || pf == MTLPixelFormatR16Uint || pf == MTLPixelFormatR16Float)
				  : (pf == MTLPixelFormatRG16Unorm || pf == MTLPixelFormatRG16Uint || pf == MTLPixelFormatRG16Float));
		const size_t bpp = is8 ? (plane == 0 ? 1 : 2) : (plane == 0 ? 2 : 4);

		texture = NULL;
		if (fmtOk && dw > 0 && dh > 0 && dw <= pw && dh <= ph && prow >= dw * bpp) {
			const MTLTextureUsage copyUsage = usage | MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
			if (hm_i27_f38_planar_mode() == 2) {
				uint64_t poff = 0;
				if (IOSurfaceLock(surface, kIOSurfaceLockReadOnly, NULL) == kIOReturnSuccess) {
					const uint8_t *b0 = (const uint8_t *)IOSurfaceGetBaseAddress(surface);
					const uint8_t *bp = (const uint8_t *)IOSurfaceGetBaseAddressOfPlane(surface, plane);
					if (b0 != NULL && bp != NULL && bp >= b0) {
						poff = (uint64_t)(bp - b0);
					}
					IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, NULL);
				}
				texture = hakios_metal_texture_new_iosurface_plane(_gpu, IOSurfaceGetID(surface), (unsigned)plane,
										   (unsigned)pf, (unsigned)dw, (unsigned)dh,
										   (unsigned)copyUsage, poff, (unsigned)prow,
										   (unsigned)pw, (unsigned)ph);
			}
			if (texture == NULL) {
				hakios_metal_texture *copy = hakios_metal_texture_new_levels(_gpu, MTLTextureType2D, (unsigned)pf,
											     (unsigned)dw, (unsigned)dh, 1, (unsigned)copyUsage);
				if (copy == NULL) {
					copy = hakios_metal_texture_new_levels(_gpu, MTLTextureType2D, (unsigned)pf,
									       (unsigned)dw, (unsigned)dh, 1,
									       (unsigned)(usage | MTLTextureUsageShaderRead));
				}
				if (copy != NULL) {
					HM_ONCE("f38 planar IOSurface ('%c%c%c%c' plane %lu, fmt %lu, %lux%lu, usage %#lx) backed by plane-aware shadow + commit writeback\\n",
						(char)(fourcc >> 24), (char)(fourcc >> 16), (char)(fourcc >> 8), (char)fourcc,
						(unsigned long)plane, (unsigned long)pf, (unsigned long)dw, (unsigned long)dh,
						(unsigned long)usage);
					hm_note_format(descriptor, surface, plane);
					t = [[HakiosMetalTexture alloc] initWithHakiosDevice:self texture:copy descriptor:descriptor usage:copyUsage];
					[t hakiosShadow:surface plane:plane];
					if (hm_i27_f38_ui_clean_on()) {
						MTLTextureSwizzleChannels sw = [descriptor swizzle];
						if (sw.red != MTLTextureSwizzleRed || sw.green != MTLTextureSwizzleGreen ||
						    sw.blue != MTLTextureSwizzleBlue || sw.alpha != MTLTextureSwizzleAlpha) {
							[t hakiosApplySwizzle:sw];
						}
					}
					return t;
				}
			}
		}
	} else {
		/* A surface is drawn into whatever usage its texture was asked with: CoreAnimation renders a material's""",
        "HakiosMetalCA.m: planar NV12 IOSurface plane 0/1 creation",
    ))

    # 5. Plane-aware hakiosWriteBackShadow, hakiosShadow:plane:, hakiosShadowYCbCr (BT.2020), hakiosConvertYCbCr bounds, hakiosRefreshShadow
    logs.append(apply_hunk(
        ca_m,
        "N07_I27_F38_PLANAR_WRITEBACK",
        """- (BOOL)hakiosIsShadow { return _shadow; }""",
        """- (BOOL)hakiosIsShadow { return _shadow; }
- (BOOL)hakiosIsPlanarShadow { return _planarShadow; } /* N07_I27_F38_PLANAR_WRITEBACK */
- (void)hakiosApplySwizzle:(MTLTextureSwizzleChannels)swizzle
{
	hakios_metal_texture *sw = hakios_metal_texture_new_swizzled(_texture, swizzle.red, swizzle.green, swizzle.blue, swizzle.alpha);
	if (sw != NULL) {
		if (_parent == nil || _ownsView) {
			hakios_metal_texture_free(_texture);
		}
		_texture = sw;
		_ownsView = YES;
		_swizzled = YES;
		_swizzle = swizzle;
	}
}""",
        "HakiosMetalCA.m: hakiosIsPlanarShadow + hakiosApplySwizzle",
    ))

    logs.append(apply_hunk(
        ca_m,
        "N07_I27_F38_WRITEBACK_PLANAR_BRANCH",
        """	if (!_shadow || _iosurface == NULL || (_usage & (MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget)) == 0) {
		return;
	}""",
        """	if (!_shadow || _iosurface == NULL || (_usage & (MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget)) == 0) {
		return;
	}
	/* N07_I27_F38_WRITEBACK_PLANAR_BRANCH: zero-alloc direct plane readback into locked IOSurface plane */
	if (_planarShadow) {
		const size_t planes = IOSurfaceGetPlaneCount(_iosurface);
		if (planes <= 1 || _iosurfacePlane >= planes) {
			return;
		}
		const double began = hm_now();
		if (IOSurfaceLock(_iosurface, 0, NULL) != kIOReturnSuccess) {
			return;
		}
		uint8_t *planeBase = (uint8_t *)IOSurfaceGetBaseAddressOfPlane(_iosurface, _iosurfacePlane);
		const size_t planeW = IOSurfaceGetWidthOfPlane(_iosurface, _iosurfacePlane);
		const size_t planeH = IOSurfaceGetHeightOfPlane(_iosurface, _iosurfacePlane);
		const size_t planeRow = IOSurfaceGetBytesPerRowOfPlane(_iosurface, _iosurfacePlane);
		const unsigned tw = hakios_metal_texture_width(_texture);
		const unsigned th = hakios_metal_texture_height(_texture);
		const unsigned cw = (unsigned)(tw < planeW ? tw : planeW);
		const unsigned ch = (unsigned)(th < planeH ? th : planeH);
		if (planeBase != NULL && cw > 0 && ch > 0 && planeRow > 0) {
			(void)hakios_metal_texture_read(_texture, 0, 0, cw, ch, planeBase, (uint64_t)planeRow);
		}
		IOSurfaceUnlock(_iosurface, 0, NULL);
		_shadowSeed = IOSurfaceGetSeed(_iosurface);
		hm_fps_shadow(NO, hm_now() - began);
		return;
	}""",
        "HakiosMetalCA.m: plane-aware hakiosWriteBackShadow",
    ))

    logs.append(apply_hunk(
        ca_m,
        "N07_I27_F38_SHADOW_PLANE_INIT",
        """- (void)hakiosShadow:(IOSurfaceRef)surface
{
	[self hakiosSetIOSurface:surface plane:0];
	_shadow = YES;
	_shadowSeed = IOSurfaceGetSeed(surface) + 1;   /* (not the surface's seed: the first refresh copies) */
	[self hakiosRefreshShadow];
}""",
        """- (void)hakiosShadow:(IOSurfaceRef)surface
{
	[self hakiosShadow:surface plane:0];
}

/* N07_I27_F38_SHADOW_PLANE_INIT */
- (void)hakiosShadow:(IOSurfaceRef)surface plane:(NSUInteger)plane
{
	[self hakiosSetIOSurface:surface plane:plane];
	_shadow = YES;
	_planarShadow = (IOSurfaceGetPlaneCount(surface) > 1 && _ycbcr == 0);
	_shadowSeed = IOSurfaceGetSeed(surface) + 1;   /* (not the surface's seed: the first refresh copies) */
	[self hakiosRefreshShadow];
}""",
        "HakiosMetalCA.m: hakiosShadow:plane:",
    ))

    # 6. BT.2020 wide-color wallpaper matrix + plane-0 bounds clamping in hakiosConvertYCbCr
    logs.append(apply_hunk(
        ca_m,
        "N07_I27_F38_BT2020_MATRIX",
        """		if (CFGetTypeID(matrix) == CFStringGetTypeID() && CFStringFind((CFStringRef)matrix, CFSTR("709"), 0).location != kCFNotFound) {
			_ycbcr = 2;
		}""",
        """		if (CFGetTypeID(matrix) == CFStringGetTypeID()) {
			/* N07_I27_F38_BT2020_MATRIX: detect BT.2020 (Display P3 / HDR wallpapers) when vayu_metal27_ui_clean=1 */
			if (hm_i27_f38_ui_clean_on() && CFStringFind((CFStringRef)matrix, CFSTR("2020"), 0).location != kCFNotFound) {
				_ycbcr = 3;
			} else if (CFStringFind((CFStringRef)matrix, CFSTR("709"), 0).location != kCFNotFound) {
				_ycbcr = 2;
			}
		}""",
        "HakiosMetalCA.m: BT.2020 wallpaper matrix detection",
    ))

    logs.append(apply_hunk(
        ca_m,
        "N07_I27_F38_YCBCR_CLAMP",
        """	const size_t w = hakios_metal_texture_width(_texture), h = hakios_metal_texture_height(_texture);
	const uint8_t *luma = IOSurfaceGetBaseAddressOfPlane(_iosurface, 0), *chroma = IOSurfaceGetBaseAddressOfPlane(_iosurface, 1);
	const size_t lumaRow = IOSurfaceGetBytesPerRowOfPlane(_iosurface, 0), chromaRow = IOSurfaceGetBytesPerRowOfPlane(_iosurface, 1);
	const size_t cw = IOSurfaceGetWidthOfPlane(_iosurface, 1), ch = IOSurfaceGetHeightOfPlane(_iosurface, 1);
	/* Kr, Kb of the matrix; G from Y = Kr R + Kg G + Kb B */
	const float kr = _ycbcr == 2 ? 0.2126f : 0.299f, kb = _ycbcr == 2 ? 0.0722f : 0.114f, kg = 1.0f - kr - kb;""",
        """	/* N07_I27_F38_YCBCR_CLAMP: clamp against plane 0 dimensions & support BT.2020 coefficients */
	const size_t tw = hakios_metal_texture_width(_texture), th = hakios_metal_texture_height(_texture);
	const size_t lw = IOSurfaceGetWidthOfPlane(_iosurface, 0), lh = IOSurfaceGetHeightOfPlane(_iosurface, 0);
	const size_t w = (hm_i27_f38_ui_clean_on() && lw > 0 && lw < tw) ? lw : tw;
	const size_t h = (hm_i27_f38_ui_clean_on() && lh > 0 && lh < th) ? lh : th;
	const uint8_t *luma = IOSurfaceGetBaseAddressOfPlane(_iosurface, 0), *chroma = IOSurfaceGetBaseAddressOfPlane(_iosurface, 1);
	const size_t lumaRow = IOSurfaceGetBytesPerRowOfPlane(_iosurface, 0), chromaRow = IOSurfaceGetBytesPerRowOfPlane(_iosurface, 1);
	const size_t cw = IOSurfaceGetWidthOfPlane(_iosurface, 1), ch = IOSurfaceGetHeightOfPlane(_iosurface, 1);
	/* Kr, Kb of the matrix (1=BT.601, 2=BT.709, 3=BT.2020); G from Y = Kr R + Kg G + Kb B */
	const float kr = _ycbcr == 3 ? 0.2627f : _ycbcr == 2 ? 0.2126f : 0.299f;
	const float kb = _ycbcr == 3 ? 0.0593f : _ycbcr == 2 ? 0.0722f : 0.114f;
	const float kg = 1.0f - kr - kb;""",
        "HakiosMetalCA.m: BT.2020 coefficients + plane-0 bounds clamp",
    ))

    # 7. Plane-aware hakiosRefreshShadow
    logs.append(apply_hunk(
        ca_m,
        "N07_I27_F38_REFRESH_PLANAR",
        """	if (_ycbcr != 0) {
		[self hakiosConvertYCbCr];
	} else {""",
        """	if (_ycbcr != 0) {
		[self hakiosConvertYCbCr];
	} else if (_planarShadow) {
		/* N07_I27_F38_REFRESH_PLANAR: read from the specific plane's base & stride */
		const size_t planes = IOSurfaceGetPlaneCount(_iosurface);
		if (planes > 1 && _iosurfacePlane < planes) {
			const uint8_t *planeBase = (const uint8_t *)IOSurfaceGetBaseAddressOfPlane(_iosurface, _iosurfacePlane);
			const size_t planeW = IOSurfaceGetWidthOfPlane(_iosurface, _iosurfacePlane);
			const size_t planeH = IOSurfaceGetHeightOfPlane(_iosurface, _iosurfacePlane);
			const size_t planeRow = IOSurfaceGetBytesPerRowOfPlane(_iosurface, _iosurfacePlane);
			const unsigned tw = hakios_metal_texture_width(_texture);
			const unsigned th = hakios_metal_texture_height(_texture);
			const unsigned cw = (unsigned)(tw < planeW ? tw : planeW);
			const unsigned ch = (unsigned)(th < planeH ? th : planeH);
			if (planeBase != NULL && cw > 0 && ch > 0 && planeRow > 0) {
				(void)hakios_metal_texture_replace(_texture, 0, 0, cw, ch, planeBase, (uint64_t)planeRow);
			}
		}
	} else {""",
        "HakiosMetalCA.m: plane-aware hakiosRefreshShadow",
    ))

    # 8. swizzleKey for non-identity swizzled textures
    logs.append(apply_hunk(
        ca_m,
        "N07_I27_F38_SWIZZLE_KEY",
        """- (unsigned)swizzleKey                    { return 0; }    /* the identity swizzle's key */""",
        """- (unsigned)swizzleKey                    { return _swizzled ? ((unsigned)_swizzle.red | ((unsigned)_swizzle.green << 8) | ((unsigned)_swizzle.blue << 16) | ((unsigned)_swizzle.alpha << 24)) : 0u; } /* N07_I27_F38_SWIZZLE_KEY */""",
        "HakiosMetalCA.m: packed swizzleKey",
    ))

    # 9. hm_shadow_targets: skip redundant refresh on planar Clear/DontCare + handle resolveTexture
    logs.append(apply_hunk(
        ca_m,
        "N07_I27_F38_SHADOW_TARGETS",
        """	for (NSUInteger i = 0; i < 8; i++) {
		id t = [[[d colorAttachments] objectAtIndexedSubscript:i] texture];

		if (t != nil && [t isKindOfClass:[HakiosMetalTexture class]] && [(HakiosMetalTexture *)t hakiosIsTurned]) {
			[(HakiosMetalCommandBuffer *)cb hakiosTurnAtCommit:t];
			continue;
		}
		if (t == nil || ![t isKindOfClass:[HakiosMetalTexture class]] || ![(HakiosMetalTexture *)t hakiosIsShadow]) {
			continue;
		}
		[(HakiosMetalTexture *)t hakiosRefreshShadow];
		/* written back by the command buffer itself as it completes, before its events and handlers (see
		 * -hakiosCompletedNow) */
		[(HakiosMetalCommandBuffer *)cb hakiosWriteBackAtCompletion:t];
	}""",
        """	/* N07_I27_F38_SHADOW_TARGETS: sync render targets AND resolveTexture; skip unnecessary refresh on planar Clear/DontCare */
	for (NSUInteger i = 0; i < 8; i++) {
		MTLRenderPassColorAttachmentDescriptor *att = [[d colorAttachments] objectAtIndexedSubscript:i];
		id t = [att texture];
		id r = [att resolveTexture];

		if (t != nil && [t isKindOfClass:[HakiosMetalTexture class]] && [(HakiosMetalTexture *)t hakiosIsTurned]) {
			[(HakiosMetalCommandBuffer *)cb hakiosTurnAtCommit:t];
		} else if (t != nil && [t isKindOfClass:[HakiosMetalTexture class]] && [(HakiosMetalTexture *)t hakiosIsShadow]) {
			if (![(HakiosMetalTexture *)t hakiosIsPlanarShadow] || [att loadAction] == MTLLoadActionLoad) {
				[(HakiosMetalTexture *)t hakiosRefreshShadow];
			}
			[(HakiosMetalCommandBuffer *)cb hakiosWriteBackAtCompletion:t];
		}
		if (hm_i27_f38_ui_clean_on() && r != nil && [r isKindOfClass:[HakiosMetalTexture class]] && [(HakiosMetalTexture *)r hakiosIsShadow]) {
			[(HakiosMetalCommandBuffer *)cb hakiosWriteBackAtCompletion:r];
		}
	}""",
        "HakiosMetalCA.m: hm_shadow_targets resolveTexture + planar load optimization",
    ))

    # 10. Blit encoder shadow refresh + writeback sync
    logs.append(apply_hunk(
        ca_m,
        "N07_I27_F38_BLIT_TEX_TO_TEX",
        """	if (hakios_metal_cb_blit(cb, from, (unsigned)sourceLevel, (unsigned)sourceOrigin.x, (unsigned)sourceOrigin.y, (unsigned)sourceSize.width,
				 (unsigned)sourceSize.height, to, (unsigned)destinationLevel, (unsigned)destinationOrigin.x,
				 (unsigned)destinationOrigin.y, (unsigned)sourceSize.width, (unsigned)sourceSize.height, 0) != 0) {""",
        """	/* N07_I27_F38_BLIT_TEX_TO_TEX: refresh shadow source and schedule writeback on shadow destination */
	if (hm_i27_f38_ui_clean_on() || [(HakiosMetalTexture *)sourceTexture hakiosIsPlanarShadow]) {
		[(HakiosMetalTexture *)sourceTexture hakiosRefreshShadow];
	}
	if ((hm_i27_f38_ui_clean_on() || [(HakiosMetalTexture *)destinationTexture hakiosIsPlanarShadow]) &&
	    [(HakiosMetalTexture *)destinationTexture hakiosIsShadow]) {
		if (destinationOrigin.x != 0 || destinationOrigin.y != 0 ||
		    sourceSize.width < [destinationTexture width] || sourceSize.height < [destinationTexture height]) {
			[(HakiosMetalTexture *)destinationTexture hakiosRefreshShadow];
		}
		[(HakiosMetalCommandBuffer *)_commandBuffer hakiosWriteBackAtCompletion:destinationTexture];
	}
	if (hakios_metal_cb_blit(cb, from, (unsigned)sourceLevel, (unsigned)sourceOrigin.x, (unsigned)sourceOrigin.y, (unsigned)sourceSize.width,
				 (unsigned)sourceSize.height, to, (unsigned)destinationLevel, (unsigned)destinationOrigin.x,
				 (unsigned)destinationOrigin.y, (unsigned)sourceSize.width, (unsigned)sourceSize.height, 0) != 0) {""",
        "HakiosMetalCA.m: Blit tex->tex shadow sync",
    ))

    logs.append(apply_hunk(
        ca_m,
        "N07_I27_F38_BLIT_BUF_TO_TEX",
        """	if (!failed) {
		failed = hakios_metal_cb_blit(cb, rows, 0, 0, 0, (unsigned)sourceSize.width, (unsigned)sourceSize.height, to,
					      (unsigned)destinationLevel, (unsigned)destinationOrigin.x, (unsigned)destinationOrigin.y,
					      (unsigned)sourceSize.width, (unsigned)sourceSize.height, 0) != 0;
	}""",
        """	/* N07_I27_F38_BLIT_BUF_TO_TEX: schedule writeback if blitting buffer into shadow destination */
	if (!failed && (hm_i27_f38_ui_clean_on() || [(HakiosMetalTexture *)destinationTexture hakiosIsPlanarShadow]) &&
	    [(HakiosMetalTexture *)destinationTexture hakiosIsShadow]) {
		[(HakiosMetalCommandBuffer *)_commandBuffer hakiosWriteBackAtCompletion:destinationTexture];
	}
	if (!failed) {
		failed = hakios_metal_cb_blit(cb, rows, 0, 0, 0, (unsigned)sourceSize.width, (unsigned)sourceSize.height, to,
					      (unsigned)destinationLevel, (unsigned)destinationOrigin.x, (unsigned)destinationOrigin.y,
					      (unsigned)sourceSize.width, (unsigned)sourceSize.height, 0) != 0;
	}""",
        "HakiosMetalCA.m: Blit buf->tex shadow writeback",
    ))

    logs.append(apply_hunk(
        ca_m,
        "N07_I27_F38_BLIT_TEX_TO_BUF",
        """	failed = hakios_metal_cb_blit(cb, from, (unsigned)sourceLevel, (unsigned)sourceOrigin.x, (unsigned)sourceOrigin.y,
				      (unsigned)sourceSize.width, (unsigned)sourceSize.height, rows, 0, 0, 0, (unsigned)sourceSize.width,
				      (unsigned)sourceSize.height, 0) != 0;""",
        """	/* N07_I27_F38_BLIT_TEX_TO_BUF: refresh shadow source before GPU readback into buffer */
	if (hm_i27_f38_ui_clean_on() || [(HakiosMetalTexture *)sourceTexture hakiosIsPlanarShadow]) {
		[(HakiosMetalTexture *)sourceTexture hakiosRefreshShadow];
	}
	failed = hakios_metal_cb_blit(cb, from, (unsigned)sourceLevel, (unsigned)sourceOrigin.x, (unsigned)sourceOrigin.y,
				      (unsigned)sourceSize.width, (unsigned)sourceSize.height, rows, 0, 0, 0, (unsigned)sourceSize.width,
				      (unsigned)sourceSize.height, 0) != 0;""",
        "HakiosMetalCA.m: Blit tex->buf shadow refresh",
    ))
    return logs


def patch_preboot_and_stage_f38(root: Path):
    logs = []
    preboot_c = find_rel(root, [
        "i27_ul/f33/vayu_preboot.c",
        "vayu_preboot.c",
    ])

    # Opt-in DCIM / ReplayKit mobile directory permissions behind vayu_i27_f38=1 vayu_replay_dirs=1
    logs.append(apply_hunk(
        preboot_c,
        "N07_I27_F38_REPLAY_DIRS",
        """    preboot_action_c();
    preboot_action_d();""",
        """    preboot_action_c();
    /* N07_I27_F38_REPLAY_DIRS: opt-in ReplayKit + DCIM/100APPLE mobile (501:501) dir readiness */
    if (vmc_bootarg_on(bootargs, "vayu_i27_f38") && vmc_bootarg_on(bootargs, "vayu_replay_dirs")) {
        static const char *const rp_dirs[] = {
            "/private/var/mobile/Library/ReplayKit",
            "/private/var/mobile/Media",
            "/private/var/mobile/Media/DCIM",
            "/private/var/mobile/Media/DCIM/100APPLE",
        };
        for (size_t di = 0; di < sizeof(rp_dirs) / sizeof(rp_dirs[0]); di++) {
            preboot_mkdir_chmod(rp_dirs[di], 0755);
            preboot_chown_best(rp_dirs[di], 501, 501);
        }
        preboot_log("Action C-f38: ReplayKit & DCIM/100APPLE ready (0755, 501:501)");
    }
    preboot_action_d();""",
        "vayu_preboot.c: opt-in ReplayKit/DCIM mobile dirs",
    ))

    # Stage f38 userland files into i27_ul/f38/
    stage_dir = root / "i27_ul" / "f38"
    stage_dir.mkdir(parents=True, exist_ok=True)
    for fname in [
        "vayu_metal27_planar_logic.h",
        "vayu_replay_policy_f38.h",
        "vayu_replay_enc.f38.m",
        "vayu_prefs27_f38_logic.h",
        "vayu_libprefs27.f38.m",
    ]:
        src = HERE / fname
        dst = stage_dir / fname
        if dst.is_file() and dst.read_bytes() == src.read_bytes():
            logs.append(f"SKIP (already staged): i27_ul/f38/{fname}")
        else:
            shutil.copy2(src, dst)
            logs.append(f"STAGED: i27_ul/f38/{fname}")
    return logs


def main():
    ap = argparse.ArgumentParser(description="Apply Round f38 n07 patches idempotently.")
    ap.add_argument("--root", default="/tmp/n07_test", help="Target workspace root (NEVER ctx/)")
    args = ap.parse_args()

    root = Path(args.root).resolve()
    if root == FORBIDDEN_CTX or FORBIDDEN_CTX in root.parents:
        print(f"ERROR: refusing to patch read-only context path: {root}", file=sys.stderr)
        return 2

    all_logs = []
    all_logs.extend(patch_metal_plugin(root))
    all_logs.extend(patch_hakios_metal_ca(root))
    all_logs.extend(patch_preboot_and_stage_f38(root))
    for line in all_logs:
        print(" ", line)
    print(f"n07_i27_replay_about: OK ({len(all_logs)} steps verified under {root})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
