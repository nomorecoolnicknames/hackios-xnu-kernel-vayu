/*
 * libhakios.app.dylib: code of ours inside an application, to find out why it dies (see inject.c
 * for how it gets there; build.sh's INJECT names the programs).
 *
 * An application that is launched and gone again in a third of a second leaves nothing behind here:
 * there is no crash reporter in this system, and what it writes on its standard error goes nowhere.
 * This gives it a standard error -- the console -- so that the Swift runtime's last words are read,
 * and says the frames of the stack when a signal kills it, under the dyld shared cache's slide,
 * which `ipsw dyld a2s <cache> <address>` turns back into names.
 */
#include <dispatch/dispatch.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include "t120_scroll.h"
#include "cam_05x_ui_logic.h" /* f41_02_inject_app_hdr */
#include "cam_05x_f42_logic.h" /* f42_02_inject_app_hdr */
#include "cam_flash_f43_logic.h" /* f43_01_inject_app_hdr */
#include <errno.h>
#include "vayu_cam_05x_f46_logic.h" /* f46_09_inject_app_hdr */
#include <mach/mach.h>
#include <libkern/OSCacheControl.h>
#include <sys/mman.h>
#include <execinfo.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <signal.h>
#include <stdarg.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>
#include <CoreFoundation/CoreFoundation.h>

extern const void *_dyld_get_shared_cache_range(size_t *length);

#define CACHE_BASE 0x180000000UL

static uintptr_t slide;
static int console = -1;
static const char *who = "?";

/* f41_02_cam_05x_helpers + f42_02_cam_05x_pill */
static void say(const char *text, size_t length);

static void
vayu_f42_logf(const char *fmt, ...)
{
	char buf[384];
	va_list ap;
	int n;
	va_start(ap, fmt);
	n = vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	if (n > 0) {
		size_t len = (size_t)(n < (int)sizeof(buf) ? n : (int)sizeof(buf) - 1);
		say(buf, len);
	}
}

static id
vayu_f42_nsnum_int(int v)
{
	Class cls = objc_getClass("NSNumber");
	if (cls == Nil) return NULL;
	return ((id (*)(Class, SEL, int))objc_msgSend)(cls, sel_registerName("numberWithInt:"), v);
}

static id
vayu_f42_nsnum_double(double v)
{
	Class cls = objc_getClass("NSNumber");
	if (cls == Nil) return NULL;
	return ((id (*)(Class, SEL, double))objc_msgSend)(cls, sel_registerName("numberWithDouble:"), v);
}

static id
vayu_f42_nsarray_objs(const id *objs, unsigned long cnt)
{
	Class cls = objc_getClass("NSArray");
	if (cls == Nil || objs == NULL || cnt == 0) return NULL;
	return ((id (*)(Class, SEL, const id *, unsigned long))objc_msgSend)(
	    cls, sel_registerName("arrayWithObjects:count:"), objs, cnt);
}

static void
vayu_f42_write_lens_ipc(uint32_t sensor, float dig_zoom)
{
	char line[48];
	int n = vayu_f42_lens_ipc_format(sensor, dig_zoom, line, sizeof(line));
	if (n <= 0) return;
	int fd = open(VAYU_F42_LENS_IPC_PATH, O_WRONLY | O_CREAT | O_TRUNC, 0666);
	if (fd >= 0) {
		(void)write(fd, line, (size_t)n);
		close(fd);
	}
}

/* ---- (a) Dynamic AVGestalt hook (GOT rebind + safe ARM64 relocating detour) ---- */

static CFStringRef vayu_f42_avgq_syms[4];
static CFStringRef vayu_f43_avgq_has_flash_sym; /* f43_01_app_state */
static bool vayu_f42_dualwide_mult_active;
static bool vayu_f43_f42_enabled;
static bool vayu_f43_zoomctl_gate;
static bool vayu_f43_avgq_05x_enabled;
static bool vayu_f43_cam_flash_enabled;
static bool vayu_f46_enabled; /* f46_09_avgq_state */
static CFStringRef vayu_f46_avgq_photo_z_sym;
static CFStringRef vayu_f46_avgq_video_z_sym;
static unsigned vayu_f42_avgq_logged_mask;
static Boolean (*vayu_f42_orig_avgq_bool)(CFStringRef);
static Boolean (*vayu_f42_orig_avgq_bool_def)(CFStringRef, Boolean);
static float   (*vayu_f42_orig_avgq_flt_def)(CFStringRef, float);

static bool
vayu_f42_match_avgq_bool_cf(CFStringRef key, bool *out_val, const char **out_name, unsigned *out_bit)
{
	if (key == NULL) return false;
	static const char *const names[3] = {
		"AVGQDeviceHasAggregateCamera",
		"AVGQRearFacingCameraSuperWideCameraCapability",
		"AVGQRearFacingTelephotoCameraCapability",
	};
	static const bool vals[3] = { true, true, false };
	if (vayu_f43_avgq_05x_enabled) { /* f43_01_avgq_flash */
		for (unsigned i = 0; i < 3u; i++) {
			if (vayu_f42_avgq_syms[i] != NULL &&
			    (key == vayu_f42_avgq_syms[i] || CFEqual(key, vayu_f42_avgq_syms[i]))) {
				*out_val = vals[i];
				*out_name = names[i];
				*out_bit = i;
				return true;
			}
		}
	}
	if (vayu_f43_cam_flash_enabled && vayu_f43_avgq_has_flash_sym != NULL &&
	    (key == vayu_f43_avgq_has_flash_sym || CFEqual(key, vayu_f43_avgq_has_flash_sym))) {
		*out_val = (access("/dev/hakios-torch", F_OK) == 0);
		*out_name = "AVGQHasFlashlight";
		*out_bit = 5u;
		return true;
	}
	char cbuf[160];
	if (CFGetTypeID(key) == CFStringGetTypeID() &&
	    CFStringGetCString(key, cbuf, sizeof(cbuf), kCFStringEncodingUTF8)) {
		enum vayu_f42_avgq_id aid = VAYU_F42_AVGQ_NONE;
		if (vayu_f43_avgq_05x_enabled && vayu_f42_avgq_match_bool_cstr(cbuf, out_val, &aid)) {
			unsigned idx = (aid >= 1 && aid <= 3) ? (unsigned)(aid - 1) : 0u;
			*out_name = names[idx];
			*out_bit = idx;
			return true;
		}
		if (vayu_f43_cam_flash_enabled &&
		    vayu_f43_avgq_match_flash_bool_cstr(cbuf, access("/dev/hakios-torch", F_OK) == 0, out_val)) {
			*out_name = "AVGQHasFlashlight";
			*out_bit = 5u;
			return true;
		}
	}
	return false;
}

static bool
vayu_f42_match_avgq_float_cf(CFStringRef key, float *out_val)
{
	if (!vayu_f43_avgq_05x_enabled || key == NULL) return false; /* f43_01_avgq_flt_gate */
	if (vayu_f42_avgq_syms[3] != NULL &&
	    (key == vayu_f42_avgq_syms[3] || CFEqual(key, vayu_f42_avgq_syms[3]))) {
		*out_val = (float)VAYU_F46_SWITCHOVER_ZOOM;
		return true;
	}
	if (vayu_f46_enabled) { /* f46_09_avgq_float_match */
		if (vayu_f46_avgq_photo_z_sym != NULL &&
		    (key == vayu_f46_avgq_photo_z_sym || CFEqual(key, vayu_f46_avgq_photo_z_sym))) {
			*out_val = (float)VAYU_F46_MAX_ZOOM_PHOTO;
			return true;
		}
		if (vayu_f46_avgq_video_z_sym != NULL &&
		    (key == vayu_f46_avgq_video_z_sym || CFEqual(key, vayu_f46_avgq_video_z_sym))) {
			*out_val = (float)VAYU_F46_MAX_ZOOM_VIDEO;
			return true;
		}
	}
	char cbuf[160];
	if (CFGetTypeID(key) == CFStringGetTypeID() &&
	    CFStringGetCString(key, cbuf, sizeof(cbuf), kCFStringEncodingUTF8)) {
		if (vayu_f46_enabled && vayu_f46_avgq_match_float(cbuf, out_val)) {
			return true;
		}
		return vayu_f42_avgq_match_float_cstr(cbuf, out_val, NULL);
	}
	return false;
}

static Boolean
vayu_f42_hook_avgq_bool(CFStringRef key)
{
	bool val = false;
	const char *kname = NULL;
	unsigned bit = 0;
	if (vayu_f42_match_avgq_bool_cf(key, &val, &kname, &bit)) {
		if ((vayu_f42_avgq_logged_mask & (1u << bit)) == 0) {
			vayu_f42_avgq_logged_mask |= (1u << bit);
			vayu_f42_logf("vayu_cam_05x_f42: AVGestaltGetBoolAnswer(%s) -> %s\n",
			    kname, val ? "YES" : "NO");
		}
		return val ? true : false;
	}
	return vayu_f42_orig_avgq_bool != NULL ? vayu_f42_orig_avgq_bool(key) : false;
}

static Boolean
vayu_f42_hook_avgq_bool_def(CFStringRef key, Boolean defval)
{
	bool val = false;
	const char *kname = NULL;
	unsigned bit = 0;
	if (vayu_f42_match_avgq_bool_cf(key, &val, &kname, &bit)) {
		if ((vayu_f42_avgq_logged_mask & (1u << (bit + 8u))) == 0) {
			vayu_f42_avgq_logged_mask |= (1u << (bit + 8u));
			vayu_f42_logf("vayu_cam_05x_f42: AVGestaltGetBoolAnswerWithDefault(%s) -> %s\n",
			    kname, val ? "YES" : "NO");
		}
		return val ? true : false;
	}
	return vayu_f42_orig_avgq_bool_def != NULL ? vayu_f42_orig_avgq_bool_def(key, defval) : defval;
}

static float
vayu_f42_hook_avgq_flt_def(CFStringRef key, float defval)
{
	float val = 1.0f;
	if (vayu_f42_match_avgq_float_cf(key, &val)) {
		if ((vayu_f42_avgq_logged_mask & (1u << 4u)) == 0) {
			vayu_f42_avgq_logged_mask |= (1u << 4u);
			vayu_f42_logf("vayu_cam_05x_f42: AVGestaltGetFloatAnswerWithDefault(SuperWideToWideRelZoom, def=%.2f) -> %.2f\n",
			    (double)defval, (double)val);
		}
		return val;
	}
	return vayu_f42_orig_avgq_flt_def != NULL ? vayu_f42_orig_avgq_flt_def(key, defval) : defval;
}

#if defined(__aarch64__)
/* Isolated 16 KB aligned signed __TEXT page for ARM64 trampolines (never shares page with installer) */
__attribute__((naked, noinline, aligned(16384), used))
static void
vayu_f42_tramp_page(void)
{
	__asm__ volatile(
		".rept 4095\n\t"
		"nop\n\t"
		".endr\n\t"
		"ret\n\t"
	);
}

static bool
vayu_f42_patch_code_range(uintptr_t addr, const void *data, size_t len)
{
	size_t ps = (size_t)getpagesize();
	uintptr_t page0 = addr & ~(uintptr_t)(ps - 1u);
	uintptr_t page1 = (addr + len - 1u) & ~(uintptr_t)(ps - 1u);
	size_t span = (size_t)(page1 - page0) + ps;
	uintptr_t self_page = ((uintptr_t)&vayu_f42_patch_code_range) & ~(uintptr_t)(ps - 1u);

	if (page0 == self_page || page1 == self_page) {
		return false;
	}
	kern_return_t kr = vm_protect(mach_task_self(), (vm_address_t)page0, (vm_size_t)span, FALSE,
	    VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY);
	if (kr != KERN_SUCCESS) {
		if (mprotect((void *)page0, span, PROT_READ | PROT_WRITE) != 0) {
			return false;
		}
	}
	memcpy((void *)addr, data, len);
	sys_icache_invalidate((void *)addr, len);
	(void)vm_protect(mach_task_self(), (vm_address_t)page0, (vm_size_t)span, FALSE,
	    VM_PROT_READ | VM_PROT_EXECUTE);
	return true;
}

static bool
vayu_f42_install_arm64_detour(const char *label, void *target_fn, void *replacement_fn,
    unsigned slot_idx, void **orig_out)
{
	uint32_t orig_insns[4];
	uint32_t tramp[VAYU_F42_ARM64_TRAMP_MAX_WORDS];
	uint32_t detour[4];
	size_t tramp_words = 0;
	uintptr_t tramp_addr;
	enum vayu_f42_arm64_status st;

	if (target_fn == NULL || replacement_fn == NULL || orig_out == NULL || slot_idx >= 8u) {
		return false;
	}
	memcpy(orig_insns, target_fn, sizeof(orig_insns));
	st = vayu_f42_arm64_build_trampoline((uint64_t)(uintptr_t)target_fn, orig_insns,
	    tramp, VAYU_F42_ARM64_TRAMP_MAX_WORDS, &tramp_words);
	if (st != VAYU_F42_ARM64_OK) {
		vayu_f42_logf("vayu_cam_05x_f42: detour SKIP %s (status=%d insns=%08x %08x %08x %08x)\n",
		    label, (int)st, orig_insns[0], orig_insns[1], orig_insns[2], orig_insns[3]);
		return false;
	}
	tramp_addr = (uintptr_t)&vayu_f42_tramp_page + (uintptr_t)slot_idx * 256u;
	if (!vayu_f42_patch_code_range(tramp_addr, tramp, tramp_words * sizeof(uint32_t))) {
		vayu_f42_logf("vayu_cam_05x_f42: detour FAIL %s (tramp page protect)\n", label);
		return false;
	}
	vayu_f42_arm64_encode_detour((uint64_t)(uintptr_t)replacement_fn, detour);
	if (!vayu_f42_patch_code_range((uintptr_t)target_fn, detour, sizeof(detour))) {
		vayu_f42_logf("vayu_cam_05x_f42: detour FAIL %s (target page protect)\n", label);
		return false;
	}
	*orig_out = (void *)tramp_addr;
	vayu_f42_logf("vayu_cam_05x_f42: detour OK %s @ %p -> tramp %p (%zu words)\n",
	    label, target_fn, (void *)tramp_addr, tramp_words);
	return true;
}
#endif

static unsigned
vayu_f42_rebind_image_got(const struct mach_header_64 *mh, intptr_t img_slide,
    void *target_fn, void *replacement_fn)
{
	unsigned patched = 0;
	if (mh == NULL || target_fn == NULL || replacement_fn == NULL || mh->magic != MH_MAGIC_64) {
		return 0;
	}
	size_t ps = (size_t)getpagesize();
	const uint8_t *lc_ptr = (const uint8_t *)(mh + 1);
	for (uint32_t i = 0; i < mh->ncmds; i++) {
		const struct load_command *lc = (const struct load_command *)lc_ptr;
		if (lc->cmd == LC_SEGMENT_64) {
			const struct segment_command_64 *seg = (const struct segment_command_64 *)lc;
			if (strncmp(seg->segname, "__DATA", 6) == 0 || strncmp(seg->segname, "__AUTH", 6) == 0) {
				const struct section_64 *sect = (const struct section_64 *)(seg + 1);
				for (uint32_t s = 0; s < seg->nsects; s++) {
					uint32_t stype = sect[s].flags & SECTION_TYPE;
					if (stype == S_NON_LAZY_SYMBOL_POINTERS || stype == S_LAZY_SYMBOL_POINTERS ||
					    strncmp(sect[s].sectname, "__got", 5) == 0 ||
					    strncmp(sect[s].sectname, "__auth_got", 10) == 0) {
						uintptr_t start = (uintptr_t)sect[s].addr + (uintptr_t)img_slide;
						size_t count = (size_t)(sect[s].size / sizeof(void *));
						void **ptrs = (void **)start;
						for (size_t k = 0; k < count; k++) {
							if (ptrs[k] == target_fn) {
								uintptr_t pg = ((uintptr_t)&ptrs[k]) & ~(uintptr_t)(ps - 1u);
								if (vm_protect(mach_task_self(), (vm_address_t)pg, (vm_size_t)ps,
								    FALSE, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY) == KERN_SUCCESS) {
									ptrs[k] = replacement_fn;
									(void)vm_protect(mach_task_self(), (vm_address_t)pg, (vm_size_t)ps,
									    FALSE, VM_PROT_READ);
									patched++;
								}
							}
						}
					}
				}
			}
		}
		lc_ptr += lc->cmdsize;
	}
	return patched;
}

static void
vayu_f42_install_avgestalt_hooks(void)
{
	static const char *const sym_names[4] = {
		"AVGQDeviceHasAggregateCamera",
		"AVGQRearFacingCameraSuperWideCameraCapability",
		"AVGQRearFacingTelephotoCameraCapability",
		"AVGQSuperWideCameraToWideCameraRelativeZoomFactor",
	};
	(void)dlopen("/System/Library/PrivateFrameworks/AVFCapture.framework/AVFCapture", RTLD_LAZY | RTLD_GLOBAL);
	(void)dlopen("/System/Library/PrivateFrameworks/CMCapture.framework/CMCapture", RTLD_LAZY | RTLD_GLOBAL);
	(void)dlopen("/System/Library/PrivateFrameworks/CameraUI.framework/CameraUI", RTLD_LAZY | RTLD_GLOBAL);

	for (unsigned i = 0; i < 4u; i++) {
		CFStringRef *sp = (CFStringRef *)dlsym(RTLD_DEFAULT, sym_names[i]);
		if (sp != NULL && *sp != NULL) {
			char sbuf[128] = "?";
			vayu_f42_avgq_syms[i] = *sp;
			if (CFGetTypeID(*sp) == CFStringGetTypeID()) {
				(void)CFStringGetCString(*sp, sbuf, sizeof(sbuf), kCFStringEncodingUTF8);
			}
			vayu_f42_logf("vayu_cam_05x_f42: AVGQ sym %s -> %p ('%s')\n", sym_names[i], (const void *)*sp, sbuf);
		} else {
			vayu_f42_logf("vayu_cam_05x_f42: AVGQ sym %s -> NOT FOUND\n", sym_names[i]);
		}
	}

	{ /* f43_01_avgq_flash_sym */
		CFStringRef *fsp = (CFStringRef *)dlsym(RTLD_DEFAULT, "AVGQHasFlashlight");
		if (fsp != NULL && *fsp != NULL) {
			vayu_f43_avgq_has_flash_sym = *fsp;
			vayu_f42_logf("vayu_cam_05x_f43: AVGQ sym AVGQHasFlashlight -> %p\n", (const void *)*fsp);
		}
	}
	{ /* f46_09_avgq_dlsym */
		CFStringRef *pzp = (CFStringRef *)dlsym(RTLD_DEFAULT, "AVGQAggregateDevicePhotoZoomFactor");
		CFStringRef *vzp = (CFStringRef *)dlsym(RTLD_DEFAULT, "AVGQAggregateDeviceVideoZoomFactor");
		if (pzp != NULL && *pzp != NULL) {
			vayu_f46_avgq_photo_z_sym = *pzp;
			vayu_f42_logf("vayu_cam_05x_f46: AVGQ sym AVGQAggregateDevicePhotoZoomFactor -> %p\n", (const void *)*pzp);
		}
		if (vzp != NULL && *vzp != NULL) {
			vayu_f46_avgq_video_z_sym = *vzp;
			vayu_f42_logf("vayu_cam_05x_f46: AVGQ sym AVGQAggregateDeviceVideoZoomFactor -> %p\n", (const void *)*vzp);
		}
	}
	void *fn_bool = dlsym(RTLD_DEFAULT, "AVGestaltGetBoolAnswer");
	void *fn_bool_def = dlsym(RTLD_DEFAULT, "AVGestaltGetBoolAnswerWithDefault");
	void *fn_flt_def = dlsym(RTLD_DEFAULT, "AVGestaltGetFloatAnswerWithDefault");
	vayu_f42_logf("vayu_cam_05x_f42: AVGestalt fns bool=%p boolDef=%p fltDef=%p\n",
	    fn_bool, fn_bool_def, fn_flt_def);

	/* Layer 1: GOT rebind inside CameraUI & Camera (safe even if target is a <16B thunk) */
	unsigned got_hits = 0;
	uint32_t img_cnt = _dyld_image_count();
	for (uint32_t i = 0; i < img_cnt; i++) {
		const char *iname = _dyld_get_image_name(i);
		if (iname == NULL) continue;
		if (strstr(iname, "/CameraUI") != NULL || strstr(iname, "/Camera.app/Camera") != NULL) {
			const struct mach_header_64 *mh = (const struct mach_header_64 *)_dyld_get_image_header(i);
			intptr_t isl = _dyld_get_image_vmaddr_slide(i);
			if (fn_bool != NULL) {
				vayu_f42_orig_avgq_bool = (Boolean (*)(CFStringRef))fn_bool;
				got_hits += vayu_f42_rebind_image_got(mh, isl, fn_bool, (void *)vayu_f42_hook_avgq_bool);
			}
			if (fn_bool_def != NULL && fn_bool_def != fn_bool) {
				vayu_f42_orig_avgq_bool_def = (Boolean (*)(CFStringRef, Boolean))fn_bool_def;
				got_hits += vayu_f42_rebind_image_got(mh, isl, fn_bool_def, (void *)vayu_f42_hook_avgq_bool_def);
			}
			if (fn_flt_def != NULL) {
				vayu_f42_orig_avgq_flt_def = (float (*)(CFStringRef, float))fn_flt_def;
				got_hits += vayu_f42_rebind_image_got(mh, isl, fn_flt_def, (void *)vayu_f42_hook_avgq_flt_def);
			}
		}
	}
	vayu_f42_logf("vayu_cam_05x_f42: AVGestalt GOT rebind hits=%u\n", got_hits);

#if defined(__aarch64__)
	/* Layer 2: Safe ARM64 relocating inline detour (catches direct shared-cache BL calls) */
	{
		void *tramp = NULL;
		if (fn_bool != NULL &&
		    vayu_f42_install_arm64_detour("AVGestaltGetBoolAnswer", fn_bool,
		        (void *)vayu_f42_hook_avgq_bool, 0u, &tramp)) {
			vayu_f42_orig_avgq_bool = (Boolean (*)(CFStringRef))tramp;
		}
		tramp = NULL;
		if (fn_bool_def != NULL && fn_bool_def != fn_bool &&
		    vayu_f42_install_arm64_detour("AVGestaltGetBoolAnswerWithDefault", fn_bool_def,
		        (void *)vayu_f42_hook_avgq_bool_def, 1u, &tramp)) {
			vayu_f42_orig_avgq_bool_def = (Boolean (*)(CFStringRef, Boolean))tramp;
		}
		tramp = NULL;
		if (fn_flt_def != NULL &&
		    vayu_f42_install_arm64_detour("AVGestaltGetFloatAnswerWithDefault", fn_flt_def,
		        (void *)vayu_f42_hook_avgq_flt_def, 2u, &tramp)) {
			vayu_f42_orig_avgq_flt_def = (float (*)(CFStringRef, float))tramp;
		}
	}
#endif
}

/* ---- (b) Verbose CAMCaptureCapabilities ivar + extended selector hooks ---- */

static IMP vayu_f41_orig_cap_init_host;
static IMP vayu_f42_orig_cap_sig_zoom;
static IMP vayu_f42_orig_cap_def_zoom;
static IMP vayu_f42_orig_cap_max_zoom;

static void
vayu_f41_patch_cap_ivars(id self)
{
	static bool logged_ivars;
	Class cc;
	unsigned hits = 0, misses = 0;

	if (self == NULL) {
		return;
	}
	cc = object_getClass(self);
	if (cc == Nil) {
		return;
	}
	for (size_t i = 0; i < VAYU_CAM_05X_IVAR_PATCH_COUNT; i++) {
		Ivar iv = class_getInstanceVariable(cc, vayu_cam_05x_ivar_patches[i].name);
		if (iv != NULL) {
			ptrdiff_t off = ivar_getOffset(iv);
			if (off > 0) {
				vayu_cam_05x_apply_ivar_at((void *)self, off, &vayu_cam_05x_ivar_patches[i]);
				hits++;
				if (!logged_ivars) {
					vayu_f42_logf("vayu_cam_05x_f42: ivar HIT  %s @ +0x%tx\n",
					    vayu_cam_05x_ivar_patches[i].name, off);
				}
			}
		} else {
			misses++;
			if (!logged_ivars) {
				vayu_f42_logf("vayu_cam_05x_f42: ivar MISS %s\n", vayu_cam_05x_ivar_patches[i].name);
			}
		}
	}
	/* Extra F42 ivar probes (best-effort) */
	{
		static const struct vayu_cam_ivar_patch extra_ivars[] = {
			{ "_backDualWideSupported", VAYU_IVAR_BOOL, 1, 0.0 },
			{ "_zoomControlSupported",  VAYU_IVAR_BOOL, 1, 0.0 },
		};
		for (size_t i = 0; i < sizeof(extra_ivars) / sizeof(extra_ivars[0]); i++) {
			Ivar iv = class_getInstanceVariable(cc, extra_ivars[i].name);
			if (iv != NULL && ivar_getOffset(iv) > 0) {
				vayu_cam_05x_apply_ivar_at((void *)self, ivar_getOffset(iv), &extra_ivars[i]);
				hits++;
				if (!logged_ivars) {
					vayu_f42_logf("vayu_cam_05x_f42: ivar HIT  %s @ +0x%tx\n",
					    extra_ivars[i].name, ivar_getOffset(iv));
				}
			}
		}
	}
	if (!logged_ivars) {
		logged_ivars = true;
		vayu_f42_logf("vayu_cam_05x_f42: CAMCaptureCapabilities ivars patched=%u missed=%u\n", hits, misses);
	}
}

static id
vayu_f41_cap_init_host(id self, SEL _cmd, long host_proc)
{
	id obj = ((id (*)(id, SEL, long))vayu_f41_orig_cap_init_host)(self, _cmd, host_proc);
	if (obj != NULL) {
		vayu_f41_patch_cap_ivars(obj);
	}
	return obj;
}

static BOOL vayu_f41_imp_yes(id _s, SEL _c) { (void)_s; (void)_c; return YES; }
static BOOL vayu_f41_imp_no(id _s, SEL _c) { (void)_s; (void)_c; return NO; }
static BOOL vayu_f41_imp_no1(id _s, SEL _c, long a) { (void)_s; (void)_c; (void)a; return NO; }
static BOOL vayu_f41_imp_no3(id _s, SEL _c, long a, long b, long d) { (void)_s; (void)_c; (void)a; (void)b; (void)d; return NO; }
static BOOL vayu_f41_imp_back_pos(id _s, SEL _c, long pos) { (void)_s; (void)_c; return pos == VAYU_CAM_POS_BACK; }
static BOOL vayu_f41_imp_platter_mode_pos(id _s, SEL _c, long mode, long pos) {
	(void)_s; (void)_c;
	return vayu_cam_05x_is_zoom_platter_for_mode_pos(mode, pos) ? YES : NO;
}
static BOOL vayu_f41_imp_widedual_mode(id _s, SEL _c, long mode, long pos, long vcfg) {
	(void)_s; (void)_c; (void)vcfg;
	return vayu_cam_05x_is_wide_dual_for_mode_pos(mode, pos) ? YES : NO;
}
static BOOL vayu_f41_imp_superwide_mode(id _s, SEL _c, long mode, long pos, long vcfg) {
	(void)_s; (void)_c; (void)vcfg;
	return vayu_cam_05x_is_super_wide_for_mode_pos(mode, pos) ? YES : NO;
}
static BOOL vayu_f42_imp_zoom_allowed_mode_dev(id _s, SEL _c, long mode, long dev, long vcfg) {
	(void)_s; (void)_c; (void)vcfg;
	bool disable = false;
	(void)vayu_f42_cap_max_zoom_for_mode_device(mode, dev, &disable);
	return disable ? NO : YES;
}
static long vayu_f41_imp_dial_style(id _s, SEL _c) { (void)_s; (void)_c; return vayu_cam_05x_zoom_dial_style(); }
static long vayu_f42_imp_zoom_disp_mode(id _s, SEL _c) { (void)_s; (void)_c; return vayu_f42_cap_zoom_control_display_mode(); }
static int  vayu_f42_imp_zoom_disp_mode_i(id _s, SEL _c) { (void)_s; (void)_c; return (int)vayu_f42_cap_zoom_control_display_mode(); }
static long vayu_f41_imp_uw_fl(id _s, SEL _c) { (void)_s; (void)_c; return 13L; }
static long vayu_f41_imp_wide_fl(id _s, SEL _c) { (void)_s; (void)_c; return 26L; }
static double vayu_f41_imp_sw_pos_d(id _s, SEL _c, long pos) { (void)_s; (void)_c; return vayu_cam_05x_switchover_zoom(pos); }
static float  vayu_f41_imp_sw_pos_f(id _s, SEL _c, long pos) { (void)_s; (void)_c; return (float)vayu_cam_05x_switchover_zoom(pos); }
static double vayu_f41_imp_sw2_d(id _s, SEL _c) { (void)_s; (void)_c; return 2.0; }
static float  vayu_f41_imp_sw2_f(id _s, SEL _c) { (void)_s; (void)_c; return 2.0f; }
static double vayu_f41_imp_disp_uw_d(id _s, SEL _c) { (void)_s; (void)_c; return vayu_f42_cap_superwide_logical_zoom(); }
static float  vayu_f42_imp_disp_uw_f(id _s, SEL _c) { (void)_s; (void)_c; return (float)vayu_f42_cap_superwide_logical_zoom(); }
static double vayu_f41_imp_disp_wide_d(id _s, SEL _c) { (void)_s; (void)_c; return 1.0; }
static double vayu_f41_imp_max_photo_d(id _s, SEL _c) { (void)_s; (void)_c; return 10.0; }
static double vayu_f41_imp_max_video_d(id _s, SEL _c) { (void)_s; (void)_c; return 6.0; }

static id
vayu_f42_imp_sig_zoom_factors(id self, SEL _cmd, long mode, long device)
{
	static unsigned logged;
	id orig = vayu_f42_orig_cap_sig_zoom != NULL ?
	    ((id (*)(id, SEL, long, long))vayu_f42_orig_cap_sig_zoom)(self, _cmd, mode, device) : NULL;
	unsigned long cnt = orig != NULL ?
	    ((unsigned long (*)(id, SEL))objc_msgSend)(orig, sel_registerName("count")) : 0UL;
	if (logged < 6u) {
		logged++;
		vayu_f42_logf("vayu_cam_05x_f42: significantZoomFactors(mode=%ld dev=%ld) orig_cnt=%lu\n",
		    mode, device, cnt);
	}
	if (cnt < 2UL) {
		double vals[4];
		unsigned n = vayu_f42_cap_significant_zoom_factors(mode, device, false, vals);
		if (n == 2u) {
			id objs[2] = { vayu_f42_nsnum_double(vals[0]), vayu_f42_nsnum_double(vals[1]) };
			if (objs[0] != NULL && objs[1] != NULL) {
				return vayu_f42_nsarray_objs(objs, 2UL);
			}
		}
	}
	return orig;
}

static double
vayu_f42_imp_def_zoom_d(id self, SEL _cmd, long mode, long device, long vcfg, long orient) /* f43_01_def_zoom_imp */
{
	static unsigned logged;
	double orig = vayu_f42_orig_cap_def_zoom != NULL ?
	    ((double (*)(id, SEL, long, long, long, long))vayu_f42_orig_cap_def_zoom)(self, _cmd, mode, device, vcfg, orient) : 1.0;
	double want = vayu_f42_cap_default_zoom_for_mode_device(mode, device, vayu_f42_dualwide_mult_active);
	double res = vayu_f43_resolve_default_zoom(mode, device, vayu_f42_dualwide_mult_active, orig);
	if (want > 1.5 && res < 1.5) res = want;
	if (logged < 8u) {
		logged++;
		vayu_f42_logf("vayu_cam_05x_f43: defaultZoomFactor(mode=%ld dev=%ld mult_active=%d) orig=%.2f -> %.2f\n",
		    mode, device, vayu_f42_dualwide_mult_active ? 1 : 0, orig, res);
	}
	return res;
}

static double
vayu_f42_imp_max_zoom_d(id self, SEL _cmd, long mode, long device, long vcfg, BOOL *should_disable)
{
	static unsigned logged;
	BOOL orig_dis = NO;
	double orig = vayu_f42_orig_cap_max_zoom != NULL ?
	    ((double (*)(id, SEL, long, long, long, BOOL *))vayu_f42_orig_cap_max_zoom)(self, _cmd, mode, device, vcfg, &orig_dis) : 1.0;
	bool want_dis = false;
	double want = vayu_f42_cap_max_zoom_for_mode_device(mode, device, &want_dis);
	double res = orig;
	BOOL dis = orig_dis;
	if (!want_dis && (orig < 2.0 || orig_dis) && vayu_f42_is_back_dualwide_ui_device(device)) {
		res = want;
		dis = NO;
	}
	if (should_disable != NULL) {
		*should_disable = dis;
	}
	if (logged < 6u) {
		logged++;
		vayu_f42_logf("vayu_cam_05x_f42: maximumZoomFactor(mode=%ld dev=%ld) orig=%.2f(dis=%d) -> %.2f(dis=%d)\n",
		    mode, device, orig, orig_dis ? 1 : 0, res, dis ? 1 : 0);
	}
	return res;
}

static unsigned vayu_f42_cap_missed, vayu_f42_cap_skipped;

static unsigned
vayu_f41_hook_sel_save(Class cc, const char *sel_name, char expect0, char expect1, IMP imp, IMP *orig_out)
{
	Method m = class_getInstanceMethod(cc, sel_registerName(sel_name));
	const char *enc;
	if (m == NULL) {
		vayu_f42_cap_missed++;
		vayu_f42_logf("vayu_cam_05x_f42: cap MISS -%s (not found)\n", sel_name);
		return 0;
	}
	enc = method_getTypeEncoding(m);
	if (enc == NULL || (enc[0] != expect0 && enc[0] != expect1)) {
		vayu_f42_cap_skipped++;
		vayu_f42_logf("vayu_cam_05x_f42: cap SKIP -%s (enc=%s want=%c/%c)\n",
		    sel_name, enc ? enc : "null", expect0, expect1);
		return 0;
	}
	IMP prev = method_setImplementation(m, imp);
	if (orig_out != NULL && *orig_out == NULL) {
		*orig_out = prev;
	}
	vayu_f42_logf("vayu_cam_05x_f42: cap HIT  -%s (%s)\n", sel_name, enc);
	return 1;
}

static unsigned
vayu_f41_hook_sel(Class cc, const char *sel_name, char expect0, char expect1, IMP imp)
{
	return vayu_f41_hook_sel_save(cc, sel_name, expect0, expect1, imp, NULL);
}

/* f46_09_cap_helpers: real iOS 16.5 (20F66) CAMCaptureCapabilities selectors & class-method hook */
static IMP vayu_f46_orig_cap_shared;
static IMP vayu_f46_orig_cap_vcfg_supported;

static unsigned
vayu_f46_hook_cls_sel_save(Class cc, const char *sel_name, char expect0, char expect1, IMP imp, IMP *orig_out)
{
	Method m = class_getClassMethod(cc, sel_registerName(sel_name));
	const char *enc;
	if (m == NULL) {
		vayu_f42_cap_missed++;
		vayu_f42_logf("vayu_cam_05x_f46: cap MISS +%s (not found)\n", sel_name);
		return 0;
	}
	enc = method_getTypeEncoding(m);
	if (enc == NULL || (enc[0] != expect0 && enc[0] != expect1)) {
		vayu_f42_cap_skipped++;
		vayu_f42_logf("vayu_cam_05x_f46: cap SKIP +%s (enc=%s want=%c/%c)\n",
		    sel_name, enc ? enc : "null", expect0, expect1);
		return 0;
	}
	IMP prev = method_setImplementation(m, imp);
	if (orig_out != NULL && *orig_out == NULL) {
		*orig_out = prev;
	}
	vayu_f42_logf("vayu_cam_05x_f46: cap HIT  +%s (%s)\n", sel_name, enc);
	return 1;
}

static id
vayu_f46_hook_cap_shared(id self, SEL _cmd)
{
	id cap = vayu_f46_orig_cap_shared != NULL ?
	    ((id (*)(id, SEL))vayu_f46_orig_cap_shared)(self, _cmd) : NULL;
	if (cap != NULL && vayu_f46_enabled) {
		vayu_f41_patch_cap_ivars(cap);
	}
	return cap;
}

static BOOL
vayu_f46_imp_cam_supported_dev(id _s, SEL _c, long dev)
{
	(void)_s; (void)_c;
	return vayu_f46_is_camera_supported_for_device(dev) ? YES : NO;
}

static BOOL
vayu_f46_imp_zoom_allowed_4(id _s, SEL _c, long mode, long dev, long vcfg, long stab)
{
	(void)_s; (void)_c; (void)vcfg; (void)stab;
	return vayu_f46_is_zoom_allowed(mode, dev) ? YES : NO;
}

static double
vayu_f46_imp_max_zoom_3(id _s, SEL _c, long mode, long dev, long vcfg)
{
	(void)_s; (void)_c; (void)vcfg;
	return vayu_f46_max_zoom_for_mode_device(mode, dev);
}

static double
vayu_f46_imp_max_zoom_4(id _s, SEL _c, long mode, long dev, long vcfg, long stab)
{
	(void)_s; (void)_c; (void)vcfg; (void)stab;
	return vayu_f46_max_zoom_for_mode_device(mode, dev);
}

static double
vayu_f46_imp_max_zoom_5(id _s, SEL _c, long mode, long dev, long vcfg, long stab, BOOL resolve)
{
	(void)_s; (void)_c; (void)vcfg; (void)stab; (void)resolve;
	return vayu_f46_max_zoom_for_mode_device(mode, dev);
}

static double
vayu_f46_imp_def_zoom_graph(id _s, SEL _c, id gcfg, long orient, BOOL *forced)
{
	(void)_s; (void)_c; (void)orient;
	long mode = VAYU_F46_UI_MODE_PHOTO, dev = VAYU_F46_UI_DEV_BACK_WIDEDUAL;
	if (gcfg != NULL) {
		SEL ms = sel_registerName("mode");
		SEL ds = sel_registerName("device");
		if (((BOOL (*)(id, SEL, SEL))objc_msgSend)(gcfg, sel_registerName("respondsToSelector:"), ms)) {
			mode = ((long (*)(id, SEL))objc_msgSend)(gcfg, ms);
		}
		if (((BOOL (*)(id, SEL, SEL))objc_msgSend)(gcfg, sel_registerName("respondsToSelector:"), ds)) {
			dev = ((long (*)(id, SEL))objc_msgSend)(gcfg, ds);
		}
	}
	if (forced != NULL) *forced = NO;
	return vayu_f46_default_zoom_for_mode_device(mode, dev);
}

static double
vayu_f46_imp_def_zoom_priv(id _s, SEL _c, long mode, long dev, long vcfg, long orient, long stab, long enc, BOOL *forced)
{
	(void)_s; (void)_c; (void)vcfg; (void)orient; (void)stab; (void)enc;
	if (forced != NULL) *forced = NO;
	return vayu_f46_default_zoom_for_mode_device(mode, dev);
}

static BOOL
vayu_f46_imp_video_cfg_supported(id self, SEL _cmd, long vcfg, long mode, long dev)
{
	long qdev = (dev == VAYU_F46_UI_DEV_BACK_WIDEDUAL || dev == VAYU_F46_UI_DEV_BACK_SUPERWIDE) ?
	    VAYU_F46_UI_DEV_BACK_WIDE : dev;
	if (vayu_f46_orig_cap_vcfg_supported != NULL) {
		return ((BOOL (*)(id, SEL, long, long, long))vayu_f46_orig_cap_vcfg_supported)(self, _cmd, vcfg, mode, qdev);
	}
	return YES;
}

static unsigned
vayu_f41_install_cam_05x_hooks(Class cc)
{
	unsigned hooked = 0;
	vayu_f42_cap_missed = 0;
	vayu_f42_cap_skipped = 0;
	Method minit = class_getInstanceMethod(cc, sel_registerName("initWithHostProcess:"));
	if (minit != NULL && vayu_f41_orig_cap_init_host == NULL) {
		vayu_f41_orig_cap_init_host = method_setImplementation(minit, (IMP)vayu_f41_cap_init_host);
		vayu_f42_logf("vayu_cam_05x_f42: cap HIT  -initWithHostProcess:\n");
		hooked++;
	} else if (minit == NULL) {
		vayu_f42_cap_missed++;
		vayu_f42_logf("vayu_cam_05x_f42: cap MISS -initWithHostProcess:\n");
	}
	static const char *const yes_sels[] = {
		"isBackSuperWideSupported", "backSuperWideSupported", "isSuperWideSupported",
		"isBackWideDualSupported", "backWideDualSupported", "isWideDualSupported", "wideDualSupported",
		"isBackDualWideSupported", "backDualWideSupported", "isDualWideSupported",
		"isZoomPlatterSupported", "zoomControlSupported",
		NULL
	};
	static const char *const no0_sels[] = {
		"isBackDualSupported", "isBackTelephotoSupported", "isBackTripleCameraSupported",
		"isDualSupported", "isTelephotoSupported", "isTripleCameraSupported",
		NULL
	};
	static const char *const no1_sels[] = {
		"isDualSupportedForDevicePosition:",
		"isTelephotoSupportedForDevicePosition:",
		"isTripleCameraSupportedForDevicePosition:",
		NULL
	};
	static const char *const no3_sels[] = {
		"isDualSupportedForMode:devicePosition:videoConfiguration:",
		"isTelephotoSupportedForMode:devicePosition:videoConfiguration:",
		"isTripleCameraSupportedForMode:devicePosition:videoConfiguration:",
		NULL
	};
	for (int i = 0; yes_sels[i] != NULL; i++) {
		hooked += vayu_f41_hook_sel(cc, yes_sels[i], 'B', 'c', (IMP)vayu_f41_imp_yes);
	}
	for (int i = 0; no0_sels[i] != NULL; i++) {
		hooked += vayu_f41_hook_sel(cc, no0_sels[i], 'B', 'c', (IMP)vayu_f41_imp_no);
	}
	for (int i = 0; no1_sels[i] != NULL; i++) {
		hooked += vayu_f41_hook_sel(cc, no1_sels[i], 'B', 'c', (IMP)vayu_f41_imp_no1);
	}
	for (int i = 0; no3_sels[i] != NULL; i++) {
		hooked += vayu_f41_hook_sel(cc, no3_sels[i], 'B', 'c', (IMP)vayu_f41_imp_no3);
	}
	hooked += vayu_f41_hook_sel(cc, "isSuperWideSupportedForDevicePosition:", 'B', 'c', (IMP)vayu_f41_imp_back_pos);
	hooked += vayu_f41_hook_sel(cc, "isWideDualSupportedForDevicePosition:", 'B', 'c', (IMP)vayu_f41_imp_back_pos);
	hooked += vayu_f41_hook_sel(cc, "isDualWideSupportedForDevicePosition:", 'B', 'c', (IMP)vayu_f41_imp_back_pos);
	hooked += vayu_f41_hook_sel(cc, "isZoomPlatterSupportedForMode:devicePosition:", 'B', 'c', (IMP)vayu_f41_imp_platter_mode_pos);
	hooked += vayu_f41_hook_sel(cc, "isWideDualSupportedForMode:devicePosition:videoConfiguration:", 'B', 'c', (IMP)vayu_f41_imp_widedual_mode);
	hooked += vayu_f41_hook_sel(cc, "isSuperWideSupportedForMode:devicePosition:videoConfiguration:", 'B', 'c', (IMP)vayu_f41_imp_superwide_mode);
	hooked += vayu_f41_hook_sel(cc, "isZoomAllowedForMode:device:videoConfiguration:", 'B', 'c', (IMP)vayu_f42_imp_zoom_allowed_mode_dev);
	hooked += vayu_f41_hook_sel(cc, "isContinuousZoomSupportedForMode:device:videoConfiguration:", 'B', 'c', (IMP)vayu_f42_imp_zoom_allowed_mode_dev);
	hooked += vayu_f41_hook_sel(cc, "zoomDialStyle", 'q', 'l', (IMP)vayu_f41_imp_dial_style);
	{
		Method m = class_getInstanceMethod(cc, sel_registerName("zoomControlDisplayMode"));
		if (m != NULL) {
			const char *enc = method_getTypeEncoding(m);
			if (enc && (enc[0] == 'q' || enc[0] == 'l')) {
				method_setImplementation(m, (IMP)vayu_f42_imp_zoom_disp_mode);
				vayu_f42_logf("vayu_cam_05x_f42: cap HIT  -zoomControlDisplayMode (%s)\n", enc);
				hooked++;
			} else if (enc && (enc[0] == 'i' || enc[0] == 'I')) {
				method_setImplementation(m, (IMP)vayu_f42_imp_zoom_disp_mode_i);
				vayu_f42_logf("vayu_cam_05x_f42: cap HIT  -zoomControlDisplayMode (%s)\n", enc);
				hooked++;
			} else {
				vayu_f42_cap_skipped++;
				vayu_f42_logf("vayu_cam_05x_f42: cap SKIP -zoomControlDisplayMode (enc=%s)\n", enc ? enc : "null");
			}
		} else {
			vayu_f42_cap_missed++;
			vayu_f42_logf("vayu_cam_05x_f42: cap MISS -zoomControlDisplayMode (not found)\n");
		}
	}
	hooked += vayu_f41_hook_sel(cc, "backSuperWideFocalLengthDisplayValue", 'q', 'l', (IMP)vayu_f41_imp_uw_fl);
	hooked += vayu_f41_hook_sel(cc, "backWideFocalLengthDisplayValue", 'q', 'l', (IMP)vayu_f41_imp_wide_fl);
	hooked += vayu_f41_hook_sel(cc, "superWideDisplayZoomFactor", 'd', 'd', (IMP)vayu_f41_imp_disp_uw_d);
	hooked += vayu_f41_hook_sel(cc, "wideDisplayZoomFactor", 'd', 'd', (IMP)vayu_f41_imp_disp_wide_d);
	hooked += vayu_f41_hook_sel(cc, "_backDualPhotoModeMaximumZoomFactor", 'd', 'd', (IMP)vayu_f41_imp_max_photo_d);
	hooked += vayu_f41_hook_sel(cc, "_backDualVideoModeMaximumZoomFactor", 'd', 'd', (IMP)vayu_f41_imp_max_video_d);
	hooked += vayu_f41_hook_sel_save(cc, "significantZoomFactorsForMode:device:", '@', '@',
	    (IMP)vayu_f42_imp_sig_zoom_factors, &vayu_f42_orig_cap_sig_zoom);
	hooked += vayu_f41_hook_sel_save(cc, "defaultZoomFactorForMode:device:videoConfiguration:captureOrientation:", 'd', 'd',
	    (IMP)vayu_f42_imp_def_zoom_d, &vayu_f42_orig_cap_def_zoom);
	hooked += vayu_f41_hook_sel_save(cc, "maximumZoomFactorForMode:device:videoConfiguration:shouldDisableZoom:", 'd', 'd',
	    (IMP)vayu_f42_imp_max_zoom_d, &vayu_f42_orig_cap_max_zoom);
	{
		static const char *const log_uw_sels[] = {
			"supportedSuperWideLogicalZoomFactor",
			"backSuperWideLogicalZoomFactor",
			NULL
		};
		for (int i = 0; log_uw_sels[i] != NULL; i++) {
			Method m = class_getInstanceMethod(cc, sel_registerName(log_uw_sels[i]));
			if (m == NULL) {
				vayu_f42_cap_missed++;
				vayu_f42_logf("vayu_cam_05x_f42: cap MISS -%s (not found)\n", log_uw_sels[i]);
			} else {
				const char *enc = method_getTypeEncoding(m);
				if (enc && (enc[0] == 'd' || enc[0] == 'f')) {
					method_setImplementation(m, enc[0] == 'd' ? (IMP)vayu_f41_imp_disp_uw_d : (IMP)vayu_f42_imp_disp_uw_f);
					vayu_f42_logf("vayu_cam_05x_f42: cap HIT  -%s (%s)\n", log_uw_sels[i], enc);
					hooked++;
				} else {
					vayu_f42_cap_skipped++;
					vayu_f42_logf("vayu_cam_05x_f42: cap SKIP -%s (enc=%s)\n", log_uw_sels[i], enc ? enc : "null");
				}
			}
		}
	}
	{
		static const char *const sw_pos_sels[] = {
			"wideDualCameraSwitchOverZoomFactorForDevicePosition:",
			"superWideToWideZoomFactorForDevicePosition:",
			NULL
		};
		for (int i = 0; sw_pos_sels[i] != NULL; i++) {
			Method m = class_getInstanceMethod(cc, sel_registerName(sw_pos_sels[i]));
			if (m == NULL) {
				vayu_f42_cap_missed++;
				vayu_f42_logf("vayu_cam_05x_f42: cap MISS -%s (not found)\n", sw_pos_sels[i]);
			} else {
				const char *enc = method_getTypeEncoding(m);
				if (enc && (enc[0] == 'd' || enc[0] == 'f')) {
					method_setImplementation(m, enc[0] == 'd' ? (IMP)vayu_f41_imp_sw_pos_d : (IMP)vayu_f41_imp_sw_pos_f);
					vayu_f42_logf("vayu_cam_05x_f42: cap HIT  -%s (%s)\n", sw_pos_sels[i], enc);
					hooked++;
				} else {
					vayu_f42_cap_skipped++;
					vayu_f42_logf("vayu_cam_05x_f42: cap SKIP -%s (enc=%s)\n", sw_pos_sels[i], enc ? enc : "null");
				}
			}
		}
	}
	{
		Method m = class_getInstanceMethod(cc, sel_registerName("_backWideDualCameraSwitchOverZoomFactor"));
		if (m == NULL) {
			vayu_f42_cap_missed++;
			vayu_f42_logf("vayu_cam_05x_f42: cap MISS -_backWideDualCameraSwitchOverZoomFactor (not found)\n");
		} else {
			const char *enc = method_getTypeEncoding(m);
			if (enc && (enc[0] == 'd' || enc[0] == 'f')) {
				method_setImplementation(m, enc[0] == 'd' ? (IMP)vayu_f41_imp_sw2_d : (IMP)vayu_f41_imp_sw2_f);
				vayu_f42_logf("vayu_cam_05x_f42: cap HIT  -_backWideDualCameraSwitchOverZoomFactor (%s)\n", enc);
				hooked++;
			} else {
				vayu_f42_cap_skipped++;
				vayu_f42_logf("vayu_cam_05x_f42: cap SKIP -_backWideDualCameraSwitchOverZoomFactor (enc=%s)\n", enc ? enc : "null");
			}
		}
	}
	if (vayu_f46_enabled) { /* f46_09_cap_install */
		hooked += vayu_f46_hook_cls_sel_save(cc, "capabilities", '@', '@',
		    (IMP)vayu_f46_hook_cap_shared, &vayu_f46_orig_cap_shared);
		hooked += vayu_f41_hook_sel(cc, "isCameraSupportedForDevice:", 'B', 'c', (IMP)vayu_f46_imp_cam_supported_dev);
		hooked += vayu_f41_hook_sel(cc, "isZoomAllowedForMode:device:videoConfiguration:videoStabilizationStrength:", 'B', 'c', (IMP)vayu_f46_imp_zoom_allowed_4);
		hooked += vayu_f41_hook_sel(cc, "maximumZoomFactorForMode:device:videoConfiguration:", 'd', 'd', (IMP)vayu_f46_imp_max_zoom_3);
		hooked += vayu_f41_hook_sel(cc, "maximumZoomFactorForMode:device:videoConfiguration:videoStabilizationStrength:", 'd', 'd', (IMP)vayu_f46_imp_max_zoom_4);
		hooked += vayu_f41_hook_sel(cc, "maximumZoomFactorForMode:device:videoConfiguration:videoStabilizationStrength:shouldResolveDevice:", 'd', 'd', (IMP)vayu_f46_imp_max_zoom_5);
		hooked += vayu_f41_hook_sel(cc, "defaultZoomFactorForGraphConfiguration:captureOrientation:overrodeWithForcedZoomValue:", 'd', 'd', (IMP)vayu_f46_imp_def_zoom_graph);
		hooked += vayu_f41_hook_sel(cc, "_defaultZoomFactorForMode:device:videoConfiguration:captureOrientation:videoStabilizationStrength:videoEncodingBehavior:overrodeWithForcedZoomValue:", 'd', 'd', (IMP)vayu_f46_imp_def_zoom_priv);
		hooked += vayu_f41_hook_sel_save(cc, "isSupportedVideoConfiguration:forMode:device:", 'B', 'c',
		    (IMP)vayu_f46_imp_video_cfg_supported, &vayu_f46_orig_cap_vcfg_supported);
	}
	vayu_f42_logf("vayu_cam_05x_f42: CAMCaptureCapabilities summary hooked=%u missed=%u skipped=%u\n",
	    hooked, vayu_f42_cap_missed, vayu_f42_cap_skipped);
	return hooked;
}

/* ---- (c) AVCaptureFigVideoDevice & AVCaptureDeviceDiscoverySession hooks ---- */

static IMP vayu_f42_orig_avdev_sw_factors;
static IMP vayu_f42_orig_avdev_min_zoom;
static IMP vayu_f42_orig_avdev_disp_mult;
static IMP vayu_f42_orig_disc_devices;

static bool
vayu_f42_avdev_is_dualwide(id dev, const char **uid_out, const char **dtype_out, long *pos_out)
{
	const char *uid = NULL, *dtype = NULL;
	long pos = VAYU_F42_AVPOS_UNSPECIFIED;

	if (dev == NULL) return false;
	id ns_uid = ((id (*)(id, SEL))objc_msgSend)(dev, sel_registerName("uniqueID"));
	if (ns_uid != NULL) {
		uid = ((const char *(*)(id, SEL))objc_msgSend)(ns_uid, sel_registerName("UTF8String"));
	}
	id ns_dt = ((id (*)(id, SEL))objc_msgSend)(dev, sel_registerName("deviceType"));
	if (ns_dt != NULL) {
		dtype = ((const char *(*)(id, SEL))objc_msgSend)(ns_dt, sel_registerName("UTF8String"));
	}
	pos = ((long (*)(id, SEL))objc_msgSend)(dev, sel_registerName("position"));
	if (uid_out) *uid_out = uid;
	if (dtype_out) *dtype_out = dtype;
	if (pos_out) *pos_out = pos;
	return vayu_f43_is_dualwide_back_avdevice(uid, dtype, pos, vayu_f43_f42_enabled); /* f43_01_avdev_d22 */
}

static id
vayu_f42_hook_avdev_sw_factors(id self, SEL _cmd)
{
	static unsigned logged;
	id orig = vayu_f42_orig_avdev_sw_factors != NULL ?
	    ((id (*)(id, SEL))vayu_f42_orig_avdev_sw_factors)(self, _cmd) : NULL;
	const char *uid = NULL, *dtype = NULL;
	long pos = 0;
	if (vayu_f42_avdev_is_dualwide(self, &uid, &dtype, &pos)) {
		unsigned long cnt = orig != NULL ?
		    ((unsigned long (*)(id, SEL))objc_msgSend)(orig, sel_registerName("count")) : 0UL;
		if (cnt == 0UL) {
			id two = vayu_f42_nsnum_int(VAYU_F42_SWITCHOVER_INT);
			if (two != NULL) {
				id arr = vayu_f42_nsarray_objs(&two, 1UL);
				if (arr != NULL) {
					if (logged++ < 4u) {
						vayu_f42_logf("vayu_cam_05x_f42: AVCaptureFigVideoDevice(%s) switchOver @[] -> @[@2]\n",
						    uid ? uid : "?");
					}
					return arr;
				}
			}
		}
	}
	return orig;
}

static double
vayu_f42_hook_avdev_min_zoom(id self, SEL _cmd)
{
	double orig = vayu_f42_orig_avdev_min_zoom != NULL ?
	    ((double (*)(id, SEL))vayu_f42_orig_avdev_min_zoom)(self, _cmd) : 1.0;
	if (vayu_f42_avdev_is_dualwide(self, NULL, NULL, NULL)) {
		return VAYU_F42_MIN_ZOOM;
	}
	return orig;
}

static double
vayu_f42_hook_avdev_disp_mult(id self, SEL _cmd) /* f43_01_disp_mult_track */
{
	static unsigned logged;
	double orig = vayu_f42_orig_avdev_disp_mult != NULL ?
	    ((double (*)(id, SEL))vayu_f42_orig_avdev_disp_mult)(self, _cmd) : 1.0;
	const char *uid = NULL, *dtype = NULL;
	long pos = VAYU_F43_AVPOS_UNSPECIFIED;
	(void)vayu_f42_avdev_is_dualwide(self, &uid, &dtype, &pos);
	bool mult_active = vayu_f42_dualwide_mult_active;
	bool overridden = false;
	double res = vayu_f43_resolve_disp_mult(uid, dtype, pos, vayu_f43_f42_enabled,
	    orig, &mult_active, &overridden);
	vayu_f42_dualwide_mult_active = mult_active;
	if (logged < 8u) {
		logged++;
		vayu_f42_logf("vayu_cam_05x_f43: AVCaptureFigVideoDevice(%s type=%s pos=%ld) dispMult %.2f -> %.2f (active=%d ovr=%d)\n",
		    uid ? uid : "?", dtype ? dtype : "?", pos, orig, res,
		    vayu_f42_dualwide_mult_active ? 1 : 0, overridden ? 1 : 0);
	}
	return res;
}

static id
vayu_f42_hook_disc_devices(id self, SEL _cmd)
{
	static unsigned logged_calls;
	id arr = vayu_f42_orig_disc_devices != NULL ?
	    ((id (*)(id, SEL))vayu_f42_orig_disc_devices)(self, _cmd) : NULL;
	if (arr != NULL && logged_calls < 4u) {
		unsigned long n = ((unsigned long (*)(id, SEL))objc_msgSend)(arr, sel_registerName("count"));
		logged_calls++;
		vayu_f42_logf("vayu_cam_05x_f42: DiscoverySession devices count=%lu\n", n);
		for (unsigned long i = 0; i < n && i < 8UL; i++) {
			id d = ((id (*)(id, SEL, unsigned long))objc_msgSend)(arr, sel_registerName("objectAtIndex:"), i);
			const char *uid = NULL, *dtype = NULL;
			long pos = 0;
			(void)vayu_f42_avdev_is_dualwide(d, &uid, &dtype, &pos);
			id sw = ((id (*)(id, SEL))objc_msgSend)(d, sel_registerName("virtualDeviceSwitchOverVideoZoomFactors"));
			unsigned long swc = sw != NULL ?
			    ((unsigned long (*)(id, SEL))objc_msgSend)(sw, sel_registerName("count")) : 0UL;
			vayu_f42_logf("vayu_cam_05x_f42:   dev[%lu] uid=%s type=%s pos=%ld sw_cnt=%lu\n",
			    i, uid ? uid : "?", dtype ? dtype : "?", pos, swc);
		}
	}
	return arr;
}

static void
vayu_f42_install_avdev_hooks(void)
{
	Class avd = objc_getClass("AVCaptureFigVideoDevice");
	Class dsc = objc_getClass("AVCaptureDeviceDiscoverySession");
	unsigned hooked = 0;

	if (avd != Nil) {
		hooked += vayu_f41_hook_sel_save(avd, "virtualDeviceSwitchOverVideoZoomFactors", '@', '@',
		    (IMP)vayu_f42_hook_avdev_sw_factors, &vayu_f42_orig_avdev_sw_factors);
		hooked += vayu_f41_hook_sel_save(avd, "minAvailableVideoZoomFactor", 'd', 'd',
		    (IMP)vayu_f42_hook_avdev_min_zoom, &vayu_f42_orig_avdev_min_zoom);
		hooked += vayu_f41_hook_sel_save(avd, "displayVideoZoomFactorMultiplier", 'd', 'd',
		    (IMP)vayu_f42_hook_avdev_disp_mult, &vayu_f42_orig_avdev_disp_mult);
	} else {
		vayu_f42_logf("vayu_cam_05x_f42: AVCaptureFigVideoDevice class NOT FOUND\n");
	}
	if (dsc != Nil) {
		hooked += vayu_f41_hook_sel_save(dsc, "devices", '@', '@',
		    (IMP)vayu_f42_hook_disc_devices, &vayu_f42_orig_disc_devices);
	}
	vayu_f42_logf("vayu_cam_05x_f42: AVFoundation device/discovery hooks=%u\n", hooked);
}

/* ---- (d) CAMZoomControl [0.5x | 1x] promotion + OV8856 <-> IMX582 delegate hook ---- */

static IMP vayu_f42_orig_zc_cfg_dual;
static IMP vayu_f42_orig_zc_cfg_toggle;
static IMP vayu_f42_orig_zc_set_factors;
static IMP vayu_f42_orig_vf_sel_btn;
static IMP vayu_f42_orig_vf_chg_zoom;
static IMP vayu_f42_orig_vf_toggle;

static bool
vayu_f42_zoom_ctrl_is_front(id zc)
{
	if (zc == NULL) return false;
	SEL dsel = sel_registerName("delegate");
	if (!((BOOL (*)(id, SEL, SEL))objc_msgSend)(zc, sel_registerName("respondsToSelector:"), dsel)) {
		return false;
	}
	id del = ((id (*)(id, SEL))objc_msgSend)(zc, dsel);
	if (del == NULL) return false;
	SEL psel = sel_registerName("_currentDevicePosition");
	if (((BOOL (*)(id, SEL, SEL))objc_msgSend)(del, sel_registerName("respondsToSelector:"), psel)) {
		long pos = ((long (*)(id, SEL))objc_msgSend)(del, psel);
		return pos == VAYU_CAM_POS_FRONT;
	}
	return false;
}

static void
vayu_f42_hook_zc_cfg_dual(id self, SEL _cmd, double z, double min_z, double dmin_z,
    double max_z, double dmax_z, double sw, double dsw)
{
	static unsigned logged;
	struct vayu_f42_dual_zoom_cfg cfg;
	bool is_front = vayu_f42_zoom_ctrl_is_front(self);

	cfg.zoom_factor = z;
	cfg.min_zoom = min_z;
	cfg.disp_min = dmin_z;
	cfg.max_zoom = max_z;
	cfg.disp_max = dmax_z;
	cfg.switch_over = sw;
	cfg.disp_switch_over = dsw;
	cfg.promoted = false;

	(void)vayu_f42_normalize_dual_zoom_config(is_front, &cfg);
	if (logged < 12u) {
		logged++;
		vayu_f42_logf("vayu_cam_05x_f42: CAMZoomControl cfgDual front=%d promoted=%d "
		    "z=%.2f->%.2f min=%.2f/%.2f max=%.2f/%.2f sw=%.2f/%.2f\n",
		    is_front ? 1 : 0, cfg.promoted ? 1 : 0, z, cfg.zoom_factor,
		    cfg.min_zoom, cfg.disp_min, cfg.max_zoom, cfg.disp_max,
		    cfg.switch_over, cfg.disp_switch_over);
	}
	if (vayu_f42_orig_zc_cfg_dual != NULL) {
		((void (*)(id, SEL, double, double, double, double, double, double, double))vayu_f42_orig_zc_cfg_dual)(
		    self, _cmd, cfg.zoom_factor, cfg.min_zoom, cfg.disp_min,
		    cfg.max_zoom, cfg.disp_max, cfg.switch_over, cfg.disp_switch_over);
	}
}

static void
vayu_f42_hook_zc_cfg_toggle(id self, SEL _cmd, double z, double dz,
    double min_z, double dmin_z, double max_z, double dmax_z)
{
	bool is_front = vayu_f42_zoom_ctrl_is_front(self);
	struct vayu_f42_dual_zoom_cfg cfg = {
		.zoom_factor = z, .min_zoom = min_z, .disp_min = dmin_z,
		.max_zoom = max_z, .disp_max = dmax_z, .switch_over = 1.0, .disp_switch_over = 1.0,
		.promoted = false,
	};
	if (vayu_f42_normalize_dual_zoom_config(is_front, &cfg) && vayu_f42_orig_zc_cfg_dual != NULL) {
		vayu_f42_logf("vayu_cam_05x_f42: CAMZoomControl cfgToggle promoted -> DualWide [0.5x | 1x] (z=%.2f max=%.2f)\n",
		    cfg.zoom_factor, cfg.max_zoom);
		((void (*)(id, SEL, double, double, double, double, double, double, double))vayu_f42_orig_zc_cfg_dual)(
		    self, sel_registerName("configureForDualDeviceWithZoomFactor:minimumZoomFactor:displayMinimumZoomFactor:"
		    "maximumZoomFactor:displayMaximumZoomFactor:dualCameraSwitchOverZoomFactor:displayDualCameraSwitchOverZoomFactor:"),
		    cfg.zoom_factor, cfg.min_zoom, cfg.disp_min, cfg.max_zoom, cfg.disp_max,
		    cfg.switch_over, cfg.disp_switch_over);
		return;
	}
	if (vayu_f42_orig_zc_cfg_toggle != NULL) {
		((void (*)(id, SEL, double, double, double, double, double, double))vayu_f42_orig_zc_cfg_toggle)(
		    self, _cmd, z, dz, min_z, dmin_z, max_z, dmax_z);
	}
}

static void
vayu_f42_hook_zc_set_factors(id self, SEL _cmd, id zf, id dzf, double cur_z, BOOL anim) /* f43_01_zc_2stop */
{
	static unsigned logged;
	bool is_front = vayu_f42_zoom_ctrl_is_front(self);
	unsigned long cnt = zf != NULL ?
	    ((unsigned long (*)(id, SEL))objc_msgSend)(zf, sel_registerName("count")) : 0UL;
	double first_dev = 1.0, first_disp = 1.0;
	if (zf != NULL && cnt > 0UL) {
		id z0 = ((id (*)(id, SEL, unsigned long))objc_msgSend)(zf, sel_registerName("objectAtIndex:"), 0UL);
		if (z0 != NULL) {
			first_dev = ((double (*)(id, SEL))objc_msgSend)(z0, sel_registerName("doubleValue"));
		}
	}
	if (dzf != NULL && ((unsigned long (*)(id, SEL))objc_msgSend)(dzf, sel_registerName("count")) > 0UL) {
		id o0 = ((id (*)(id, SEL, unsigned long))objc_msgSend)(dzf, sel_registerName("objectAtIndex:"), 0UL);
		if (o0 != NULL) {
			first_disp = ((double (*)(id, SEL))objc_msgSend)(o0, sel_registerName("doubleValue"));
		}
	}
	struct vayu_f43_pill_stops pill;
	double orig_cur_z = cur_z;
	bool do_prom = vayu_f43_promote_pill_2stop(vayu_f43_zoomctl_gate, is_front, cnt, first_disp, cur_z, &pill);
	if (do_prom) {
		id nz[2] = { vayu_f42_nsnum_double(pill.dev_z[0]), vayu_f42_nsnum_double(pill.dev_z[1]) };
		id nd[2] = { vayu_f42_nsnum_double(pill.disp_z[0]), vayu_f42_nsnum_double(pill.disp_z[1]) };
		id nzf = (nz[0] != NULL && nz[1] != NULL) ? vayu_f42_nsarray_objs(nz, 2UL) : NULL;
		id ndzf = (nd[0] != NULL && nd[1] != NULL) ? vayu_f42_nsarray_objs(nd, 2UL) : NULL;
		if (nzf != NULL && ndzf != NULL) {
			zf = nzf;
			dzf = ndzf;
			cur_z = pill.cur_z;
		} else {
			do_prom = false;
		}
	}
	if (logged < 12u) {
		logged++;
		vayu_f42_logf("vayu_cam_05x_f43: _setZoomFactors cap %s orig(cnt=%lu z0=%.2f d0=%.2f cur=%.2f front=%d gate=%d) -> %s z=%.2f\n",
		    do_prom ? "HIT" : "MISS", cnt, first_dev, first_disp, orig_cur_z,
		    is_front ? 1 : 0, vayu_f43_zoomctl_gate ? 1 : 0,
		    do_prom ? "{1.0,2.0}/{0.5,1.0} [0.5x|1x]" : "orig", cur_z);
	}
	if (vayu_f42_orig_zc_set_factors != NULL) {
		((void (*)(id, SEL, id, id, double, BOOL))vayu_f42_orig_zc_set_factors)(self, _cmd, zf, dzf, cur_z, anim);
	}
}

/* f46_09_zoom_ctrl_hooks: real iOS 16.5 (20F66) 3-point DualWide CAMZoomControlUtilities & CAMZoomControl hooks */
static IMP vayu_f46_orig_zcu_should_cont;
static IMP vayu_f46_orig_zc_cfg_cont;
static IMP vayu_f46_orig_zc_cfg_internal;
static IMP vayu_f46_orig_zc_cfg_toggle2;

static id
vayu_f46_make_nsnum_array(const double *vals, unsigned count)
{
	Class nsnum = objc_getClass("NSNumber");
	Class nsarr = objc_getClass("NSArray");
	if (nsnum == Nil || nsarr == Nil || vals == NULL || count == 0u || count > 4u) return NULL;
	id objs[4];
	SEL nsel = sel_registerName("numberWithDouble:");
	for (unsigned i = 0; i < count; i++) {
		objs[i] = ((id (*)(id, SEL, double))objc_msgSend)((id)nsnum, nsel, vals[i]);
		if (objs[i] == NULL) return NULL;
	}
	return ((id (*)(id, SEL, const id *, unsigned long))objc_msgSend)(
	    (id)nsarr, sel_registerName("arrayWithObjects:count:"), objs, (unsigned long)count);
}

static id
vayu_f46_make_zoom_points(const struct vayu_f46_platter_plan *plan, id *zf_out, id *dzf_out)
{
	if (plan == NULL || plan->point_count != 3u) return NULL;
	id zf = vayu_f46_make_nsnum_array(plan->zoom_factors, 3u);
	id dzf = vayu_f46_make_nsnum_array(plan->display_factors, 3u);
	if (zf_out != NULL) *zf_out = zf;
	if (dzf_out != NULL) *dzf_out = dzf;
	Class zpc = objc_getClass("CAMZoomPoint");
	if (zpc == Nil || zf == NULL || dzf == NULL) return NULL;
	SEL psel = sel_registerName("zoomPointsWithFactors:displayZoomFactors:");
	if (!((BOOL (*)(id, SEL, SEL))objc_msgSend)((id)zpc, sel_registerName("respondsToSelector:"), psel)) {
		return NULL;
	}
	return ((id (*)(id, SEL, id, id))objc_msgSend)((id)zpc, psel, zf, dzf);
}

static BOOL
vayu_f46_hook_zcu_should_cont(id self, SEL _cmd, long mode, long device, long vcfg, long stab,
    id *zoom_factors_out, id *display_zoom_factors_out)
{
	static unsigned logged;
	struct vayu_f46_platter_plan plan;
	if (vayu_f46_enabled && vayu_f46_build_platter_plan(mode, device, &plan)) {
		id zf = vayu_f46_make_nsnum_array(plan.zoom_factors, plan.point_count);
		id dzf = vayu_f46_make_nsnum_array(plan.display_factors, plan.point_count);
		if (zf != NULL && dzf != NULL) {
			if (zoom_factors_out != NULL) *zoom_factors_out = zf;
			if (display_zoom_factors_out != NULL) *display_zoom_factors_out = dzf;
			if (logged < 8u) {
				logged++;
				vayu_f42_logf("vayu_cam_05x_f46: shouldApplyContinuousZoom(mode=%ld dev=%ld) -> YES 3pt [%.1f,%.1f,%.1f]/[%.1f,%.1f,%.1f]\n",
				    mode, device, plan.zoom_factors[0], plan.zoom_factors[1], plan.zoom_factors[2],
				    plan.display_factors[0], plan.display_factors[1], plan.display_factors[2]);
			}
			return YES;
		}
	}
	if (vayu_f46_orig_zcu_should_cont != NULL) {
		return ((BOOL (*)(id, SEL, long, long, long, long, id *, id *))vayu_f46_orig_zcu_should_cont)(
		    self, _cmd, mode, device, vcfg, stab, zoom_factors_out, display_zoom_factors_out);
	}
	return NO;
}

static void
vayu_f46_inspect_zoom_points(id zpts, unsigned *cnt_out, double *d0_out, double *d1_out, double *zmax_out)
{
	unsigned cnt = 0u;
	double d0 = 1.0, d1 = 1.0, zmax = 10.0;
	if (zpts != NULL) {
		unsigned long n = ((unsigned long (*)(id, SEL))objc_msgSend)(zpts, sel_registerName("count"));
		cnt = (n > 16UL) ? 16u : (unsigned)n;
		SEL dsel = sel_registerName("displayZoomFactor");
		SEL zsel = sel_registerName("zoomFactor");
		SEL rsel = sel_registerName("respondsToSelector:");
		if (cnt > 0u) {
			id p0 = ((id (*)(id, SEL, unsigned long))objc_msgSend)(zpts, sel_registerName("objectAtIndex:"), 0UL);
			if (p0 != NULL && ((BOOL (*)(id, SEL, SEL))objc_msgSend)(p0, rsel, dsel)) {
				d0 = ((double (*)(id, SEL))objc_msgSend)(p0, dsel);
			}
		}
		if (cnt > 1u) {
			id p1 = ((id (*)(id, SEL, unsigned long))objc_msgSend)(zpts, sel_registerName("objectAtIndex:"), 1UL);
			if (p1 != NULL && ((BOOL (*)(id, SEL, SEL))objc_msgSend)(p1, rsel, dsel)) {
				d1 = ((double (*)(id, SEL))objc_msgSend)(p1, dsel);
			}
			id pl = ((id (*)(id, SEL, unsigned long))objc_msgSend)(zpts, sel_registerName("objectAtIndex:"), (unsigned long)(cnt - 1u));
			if (pl != NULL && ((BOOL (*)(id, SEL, SEL))objc_msgSend)(pl, rsel, zsel)) {
				zmax = ((double (*)(id, SEL))objc_msgSend)(pl, zsel);
			}
		}
	}
	*cnt_out = cnt; *d0_out = d0; *d1_out = d1; *zmax_out = zmax;
}

static BOOL
vayu_f46_hook_zc_cfg_cont(id self, SEL _cmd, double zoom_f, id zoom_pts, BOOL anim)
{
	static unsigned logged;
	bool is_front = vayu_f42_zoom_ctrl_is_front(self);
	unsigned cnt = 0u;
	double d0 = 1.0, d1 = 1.0, zmax = 10.0;
	vayu_f46_inspect_zoom_points(zoom_pts, &cnt, &d0, &d1, &zmax);
	struct vayu_f46_platter_plan plan;
	double fixed_z = zoom_f;
	if (vayu_f46_enabled && vayu_f46_should_promote_zoom_points(is_front, cnt, d0, d1, zmax, zoom_f, &plan, &fixed_z)) {
		id new_pts = vayu_f46_make_zoom_points(&plan, NULL, NULL);
		if (new_pts != NULL) {
			if (logged < 8u) {
				logged++;
				vayu_f42_logf("vayu_cam_05x_f46: configureForContinuousZoom promoted cnt=%u d0=%.2f d1=%.2f z=%.2f -> 3pt [0.5|1x] z=%.2f\n",
				    cnt, d0, d1, zoom_f, fixed_z);
			}
			zoom_pts = new_pts;
			zoom_f = fixed_z;
		}
	}
	if (vayu_f46_orig_zc_cfg_cont != NULL) {
		return ((BOOL (*)(id, SEL, double, id, BOOL))vayu_f46_orig_zc_cfg_cont)(self, _cmd, zoom_f, zoom_pts, anim);
	}
	return NO;
}

static void
vayu_f46_hook_zc_cfg_internal(id self, SEL _cmd, long mode, double zoom_f, id zoom_pts,
    id zoom_factors, id display_zoom_factors, long content_type, BOOL compact_platter, BOOL anim)
{
	static unsigned logged;
	bool is_front = vayu_f42_zoom_ctrl_is_front(self);
	unsigned cnt = 0u;
	double d0 = 1.0, d1 = 1.0, zmax = 10.0;
	if (display_zoom_factors != NULL) {
		unsigned long n = ((unsigned long (*)(id, SEL))objc_msgSend)(display_zoom_factors, sel_registerName("count"));
		cnt = (n > 16UL) ? 16u : (unsigned)n;
		if (cnt > 0u) {
			id o0 = ((id (*)(id, SEL, unsigned long))objc_msgSend)(display_zoom_factors, sel_registerName("objectAtIndex:"), 0UL);
			if (o0 != NULL) d0 = ((double (*)(id, SEL))objc_msgSend)(o0, sel_registerName("doubleValue"));
		}
		if (cnt > 1u) {
			id o1 = ((id (*)(id, SEL, unsigned long))objc_msgSend)(display_zoom_factors, sel_registerName("objectAtIndex:"), 1UL);
			if (o1 != NULL) d1 = ((double (*)(id, SEL))objc_msgSend)(o1, sel_registerName("doubleValue"));
		}
	}
	if (zoom_factors != NULL) {
		unsigned long zn = ((unsigned long (*)(id, SEL))objc_msgSend)(zoom_factors, sel_registerName("count"));
		if (zn > 0UL) {
			id ol = ((id (*)(id, SEL, unsigned long))objc_msgSend)(zoom_factors, sel_registerName("objectAtIndex:"), zn - 1UL);
			if (ol != NULL) zmax = ((double (*)(id, SEL))objc_msgSend)(ol, sel_registerName("doubleValue"));
		}
	}
	struct vayu_f46_platter_plan plan;
	double fixed_z = zoom_f;
	if (vayu_f46_enabled && (mode != VAYU_F46_ZC_MODE_CONTINUOUS ||
	    vayu_f46_should_promote_zoom_points(is_front, cnt, d0, d1, zmax, zoom_f, &plan, &fixed_z))) {
		if (!is_front && vayu_f46_should_promote_zoom_points(false, cnt, d0, d1, zmax, zoom_f, &plan, &fixed_z)) {
			id new_zf = NULL, new_dzf = NULL;
			id new_pts = vayu_f46_make_zoom_points(&plan, &new_zf, &new_dzf);
			if (new_pts != NULL && new_zf != NULL && new_dzf != NULL) {
				if (logged < 8u) {
					logged++;
					vayu_f42_logf("vayu_cam_05x_f46: _configureForControlMode(%ld->0) cnt=%u d0=%.2f d1=%.2f z=%.2f->%.2f [0.5|1x]\n",
					    mode, cnt, d0, d1, zoom_f, fixed_z);
				}
				mode = VAYU_F46_ZC_MODE_CONTINUOUS;
				zoom_f = fixed_z;
				zoom_pts = new_pts;
				zoom_factors = new_zf;
				display_zoom_factors = new_dzf;
			}
		} else if (!is_front && mode != VAYU_F46_ZC_MODE_CONTINUOUS && cnt == 3u) {
			mode = VAYU_F46_ZC_MODE_CONTINUOUS;
		}
	}
	if (vayu_f46_orig_zc_cfg_internal != NULL) {
		((void (*)(id, SEL, long, double, id, id, id, long, BOOL, BOOL))vayu_f46_orig_zc_cfg_internal)(
		    self, _cmd, mode, zoom_f, zoom_pts, zoom_factors, display_zoom_factors, content_type, compact_platter, anim);
	}
}

static void
vayu_f46_hook_zc_cfg_toggle2(id self, SEL _cmd, double zoom_f, double disp_f)
{
	bool is_front = vayu_f42_zoom_ctrl_is_front(self);
	if (vayu_f46_enabled && !is_front && vayu_f46_orig_zc_cfg_cont != NULL) {
		struct vayu_f46_platter_plan plan;
		if (vayu_f46_build_platter_plan(VAYU_F46_UI_MODE_PHOTO, VAYU_F46_UI_DEV_BACK_WIDEDUAL, &plan)) {
			id new_pts = vayu_f46_make_zoom_points(&plan, NULL, NULL);
			if (new_pts != NULL) {
				vayu_f42_logf("vayu_cam_05x_f46: configureForToggleOnly(%.2f/%.2f) promoted -> 3pt DualWide [0.5|1x]\n", zoom_f, disp_f);
				(void)((BOOL (*)(id, SEL, double, id, BOOL))vayu_f46_orig_zc_cfg_cont)(
				    self, sel_registerName("configureForContinuousZoomWithZoomFactor:zoomPoints:animated:"),
				    plan.initial_zoom, new_pts, NO);
				return;
			}
		}
	}
	if (vayu_f46_orig_zc_cfg_toggle2 != NULL) {
		((void (*)(id, SEL, double, double))vayu_f46_orig_zc_cfg_toggle2)(self, _cmd, zoom_f, disp_f);
	}
}

static void
vayu_f42_hook_vf_sel_btn(id self, SEL _cmd, id zc, unsigned long idx, double disp_z)
{
	struct vayu_f46_sensor_switch sw = vayu_f46_map_display_zoom(disp_z, VAYU_F46_MAX_ZOOM_PHOTO);
	vayu_f42_logf("vayu_cam_05x_f46: zoomControl didChangeSelectedButtonIndex=%lu disp=%.2f -> sensor %u (role=%u dig=%.2f)\n",
	    idx, disp_z, sw.hw_sensor_id, sw.role_index, (double)sw.digital_zoom);
	vayu_f42_write_lens_ipc(sw.hw_sensor_id, sw.digital_zoom);
	if (vayu_f42_orig_vf_sel_btn != NULL) {
		((void (*)(id, SEL, id, unsigned long, double))vayu_f42_orig_vf_sel_btn)(self, _cmd, zc, idx, disp_z);
	}
}

static void
vayu_f42_hook_vf_chg_zoom(id self, SEL _cmd, id zc, double zoom_f, long itype)
{
	static uint32_t last_sensor = 0;
	struct vayu_f46_sensor_switch sw;
	if (zc != NULL && ((BOOL (*)(id, SEL, SEL))objc_msgSend)(zc, sel_registerName("respondsToSelector:"),
	    sel_registerName("displayZoomFactor"))) {
		double dz = ((double (*)(id, SEL))objc_msgSend)(zc, sel_registerName("displayZoomFactor"));
		sw = (isfinite(dz) && dz > 0.1) ? vayu_f46_map_display_zoom(dz, VAYU_F46_MAX_ZOOM_PHOTO) :
		    vayu_f46_map_logical_zoom(zoom_f, VAYU_F46_MAX_ZOOM_PHOTO);
	} else {
		sw = vayu_f46_map_logical_zoom(zoom_f, VAYU_F46_MAX_ZOOM_PHOTO);
	}
	if (sw.hw_sensor_id != last_sensor) {
		last_sensor = sw.hw_sensor_id;
		vayu_f42_logf("vayu_cam_05x_f46: zoomControl didChangeZoomFactor=%.2f (disp=%.2f itype=%ld) -> sensor %u (role=%u dig=%.2f)\n",
		    zoom_f, sw.display_zoom, itype, sw.hw_sensor_id, sw.role_index, (double)sw.digital_zoom);
	}
	vayu_f42_write_lens_ipc(sw.hw_sensor_id, sw.digital_zoom);
	if (vayu_f42_orig_vf_chg_zoom != NULL) {
		((void (*)(id, SEL, id, double, long))vayu_f42_orig_vf_chg_zoom)(self, _cmd, zc, zoom_f, itype);
	}
}

static void
vayu_f42_hook_vf_toggle(id self, SEL _cmd, id zc)
{
	vayu_f42_logf("vayu_cam_05x_f42: toggleBetweenZoomFactorsForZoomControl:\n");
	if (vayu_f42_orig_vf_toggle != NULL) {
		((void (*)(id, SEL, id))vayu_f42_orig_vf_toggle)(self, _cmd, zc);
	}
	if (zc != NULL && ((BOOL (*)(id, SEL, SEL))objc_msgSend)(zc, sel_registerName("respondsToSelector:"),
	    sel_registerName("displayZoomFactor"))) {
		double dz = ((double (*)(id, SEL))objc_msgSend)(zc, sel_registerName("displayZoomFactor"));
		float dig = 1.0f;
		uint32_t sensor = vayu_f42_sensor_for_display_zoom(dz, &dig);
		vayu_f42_write_lens_ipc(sensor, dig);
	}
}

static void
vayu_f42_install_zoom_ctrl_hooks(void)
{
	Class zc = objc_getClass("CAMZoomControl");
	Class vf = objc_getClass("CAMViewfinderViewController");
	unsigned hooked = 0;

	/* Always open at 1x Wide (IMX582) on Camera launch */
	vayu_f42_write_lens_ipc(VAYU_F42_SENSOR_IMX582, 1.0f);

	Class zcu = objc_getClass("CAMZoomControlUtilities"); /* f46_09_zoom_ctrl_install */
	if (zcu != Nil && vayu_f46_enabled) {
		hooked += vayu_f46_hook_cls_sel_save(zcu,
		    "shouldApplyContinuousZoomForMode:device:videoConfiguration:videoStabilizationStrength:zoomFactors:displayZoomFactors:",
		    'B', 'c', (IMP)vayu_f46_hook_zcu_should_cont, &vayu_f46_orig_zcu_should_cont);
	}
	if (zc != Nil) {
		if (vayu_f46_enabled) {
			hooked += vayu_f41_hook_sel_save(zc,
			    "configureForContinuousZoomWithZoomFactor:zoomPoints:animated:",
			    'B', 'c', (IMP)vayu_f46_hook_zc_cfg_cont, &vayu_f46_orig_zc_cfg_cont);
			hooked += vayu_f41_hook_sel_save(zc,
			    "_configureForControlMode:zoomFactor:zoomPoints:zoomFactors:displayZoomFactors:zoomButtonContentType:compactPlatterLayout:animated:",
			    'v', 'v', (IMP)vayu_f46_hook_zc_cfg_internal, &vayu_f46_orig_zc_cfg_internal);
			hooked += vayu_f41_hook_sel_save(zc,
			    "configureForToggleOnlyWithZoomFactor:displayZoomFactor:",
			    'v', 'v', (IMP)vayu_f46_hook_zc_cfg_toggle2, &vayu_f46_orig_zc_cfg_toggle2);
		}
		hooked += vayu_f41_hook_sel_save(zc,
		    "configureForDualDeviceWithZoomFactor:minimumZoomFactor:displayMinimumZoomFactor:"
		    "maximumZoomFactor:displayMaximumZoomFactor:dualCameraSwitchOverZoomFactor:displayDualCameraSwitchOverZoomFactor:",
		    'v', 'v', (IMP)vayu_f42_hook_zc_cfg_dual, &vayu_f42_orig_zc_cfg_dual);
		hooked += vayu_f41_hook_sel_save(zc,
		    "configureForToggleOnlyWithZoomFactor:displayZoomFactor:minimumZoomFactor:"
		    "displayMinimumZoomFactor:maximumZoomFactor:displayMaximumZoomFactor:",
		    'v', 'v', (IMP)vayu_f42_hook_zc_cfg_toggle, &vayu_f42_orig_zc_cfg_toggle);
		hooked += vayu_f41_hook_sel_save(zc,
		    "_setZoomFactors:displayZoomFactors:zoomFactor:animated:",
		    'v', 'v', (IMP)vayu_f42_hook_zc_set_factors, &vayu_f42_orig_zc_set_factors);
	} else {
		vayu_f42_logf("vayu_cam_05x_f42: CAMZoomControl class NOT FOUND\n");
	}
	if (vf != Nil) {
		hooked += vayu_f41_hook_sel_save(vf,
		    "zoomControl:didChangeSelectedButtonIndex:displayZoomFactor:",
		    'v', 'v', (IMP)vayu_f42_hook_vf_sel_btn, &vayu_f42_orig_vf_sel_btn);
		hooked += vayu_f41_hook_sel_save(vf,
		    "zoomControl:didChangeZoomFactor:interactionType:",
		    'v', 'v', (IMP)vayu_f42_hook_vf_chg_zoom, &vayu_f42_orig_vf_chg_zoom);
		hooked += vayu_f41_hook_sel_save(vf,
		    "toggleBetweenZoomFactorsForZoomControl:",
		    'v', 'v', (IMP)vayu_f42_hook_vf_toggle, &vayu_f42_orig_vf_toggle);
	} else {
		vayu_f42_logf("vayu_cam_05x_f42: CAMViewfinderViewController class NOT FOUND\n");
	}
	vayu_f42_logf("vayu_cam_05x_f42: CAMZoomControl/Viewfinder hooks=%u\n", hooked);
}

static BOOL
vayu_f43_imp_avflashlight_has(id _s, SEL _c) /* f43_01_app_flash_hooks */
{
	(void)_s; (void)_c;
	return access("/dev/hakios-torch", F_OK) == 0 ? YES : NO;
}

static void
vayu_f43_install_flash_hooks(void)
{
	bool has_torch = (access("/dev/hakios-torch", F_OK) == 0);
	unsigned hooked = 0;
	(void)dlopen("/System/Library/PrivateFrameworks/AVFCapture.framework/AVFCapture", RTLD_LAZY | RTLD_GLOBAL);
	(void)dlopen("/System/Library/PrivateFrameworks/CameraUI.framework/CameraUI", RTLD_LAZY | RTLD_GLOBAL);
	if (!has_torch) {
		vayu_f42_logf("vayu_cam_flash_f43: /dev/hakios-torch absent, skipping flash UI hooks\n");
		return;
	}
	Class flc = objc_getClass("AVFlashlight");
	if (flc != Nil) {
		Method m = class_getClassMethod(flc, sel_registerName("hasFlashlight"));
		if (m != NULL) {
			method_setImplementation(m, (IMP)vayu_f43_imp_avflashlight_has);
			hooked++;
		}
	}
	Class cc = objc_getClass("CAMCaptureCapabilities");
	if (cc != Nil) {
		static const char *const yes_flash_sels[] = {
			"isBackFlashSupported", "backFlashSupported",
			"isBackTorchSupported", "backTorchSupported",
			NULL
		};
		static const char *const pos_flash_sels[] = {
			"isFlashSupportedForDevicePosition:",
			"isTorchSupportedForDevicePosition:",
			NULL
		};
		for (int i = 0; yes_flash_sels[i] != NULL; i++) {
			hooked += vayu_f41_hook_sel(cc, yes_flash_sels[i], 'B', 'c', (IMP)vayu_f41_imp_yes);
		}
		for (int i = 0; pos_flash_sels[i] != NULL; i++) {
			hooked += vayu_f41_hook_sel(cc, pos_flash_sels[i], 'B', 'c', (IMP)vayu_f41_imp_back_pos);
		}
	}
	vayu_f42_logf("vayu_cam_flash_f43: Camera.app flash/torch hooks=%u (torch=present)\n", hooked);
}

static void
say(const char *text, size_t length)
{
	if (console < 0) {
		console = open("/dev/console", O_WRONLY);
	}
	(void)write(console >= 0 ? console : 2, text, length);
}

static void
killed(int number, siginfo_t *info, void *context)
{
	void *frames[32];
	char line[900];
	int n = backtrace(frames, 32), k;

	(void)context;
	k = snprintf(line, sizeof(line), "hakios: %s: SIGNAL %d at %p (the cache's slide %#lx), the stack:", who, number,
	    info != NULL ? info->si_addr : NULL, (unsigned long)slide);
	for (int i = 0; i < n && k < (int)sizeof(line) - 24; i++) {
		k += snprintf(line + k, sizeof(line) - (size_t)k, " %#lx", (unsigned long)((uintptr_t)frames[i] - slide));
	}
	line[k++] = '\n';
	say(line, (size_t)k);
	signal(number, SIG_DFL);
	raise(number);
}

/*
 * Two things an application does on its way to a download, said out loud. Sileo queues a package and
 * nothing happens: no connection is made and no error is shown, so the question is how far it gets --
 * does it ask UIKit for a background task (a round trip to another daemon, which can wait for ever if
 * that daemon does not answer), and does it ever start a URL session task, for what address.
 */
static unsigned long (*begin_task)(id, SEL, id);
static void (*resume_task)(id, SEL);

static unsigned long
watched_begin_task(id self, SEL cmd, id handler)
{
	unsigned long task;
	char line[160];
	int n;

	n = snprintf(line, sizeof(line), "hakios: %s: asking UIKit for a background task\n", who);
	say(line, (size_t)(n > 0 ? n : 0));
	task = begin_task(self, cmd, handler);
	n = snprintf(line, sizeof(line), "hakios: %s: the background task is %lu\n", who, task);
	say(line, (size_t)(n > 0 ? n : 0));
	return task;
}

static void
watched_resume_task(id self, SEL cmd)
{
	const char *(*string)(id, SEL) = (const char *(*)(id, SEL))objc_msgSend;
	id (*get)(id, SEL) = (id (*)(id, SEL))objc_msgSend;
	const char *url = "?";
	char line[700];
	id request, address, text;
	int n;

	request = get(self, sel_registerName("originalRequest"));
	address = request != NULL ? get(request, sel_registerName("URL")) : NULL;
	text = address != NULL ? get(address, sel_registerName("absoluteString")) : NULL;
	if (text != NULL) {
		url = string(text, sel_registerName("UTF8String"));
	}
	n = snprintf(line, sizeof(line), "hakios: %s: starting a session task for %s\n", who,
	    url != NULL ? url : "?");
	say(line, (size_t)(n > 0 ? n : 0));
	resume_task(self, cmd);
}

/*
 * One setting of Sileo's, set for it at every start: "Show Packages From Canister" (ShowProvisional,
 * on by default). Canister is the search service Sileo asks about packages, and where its servers
 * cannot be reached the asking never stops -- 3810 session tasks in two minutes in one run here,
 * and the download of a package never gets its turn among them. With the setting off Sileo keeps to
 * the repositories themselves, which work. The prefix lives in memory and is new at every boot, so
 * there is nowhere to keep this but here. It is done on the main queue, not here in the library's
 * own initializer: at that point Foundation is loaded but has not run its own initializers yet, and
 * asking it for the defaults then kills the application before it says a word.
 */
static void
keep_to_the_repositories(void)
{
	id (*get)(id, SEL) = (id (*)(id, SEL))objc_msgSend;
	id (*from_text)(id, SEL, const char *) = (id (*)(id, SEL, const char *))objc_msgSend;
	void (*set_bool)(id, SEL, signed char, id) = (void (*)(id, SEL, signed char, id))objc_msgSend;
	id defaults = (id)objc_getClass("NSUserDefaults");
	id key = from_text((id)objc_getClass("NSString"), sel_registerName("stringWithUTF8String:"), "ShowProvisional");

	if (defaults == NULL || key == NULL) {
		return;
	}
	defaults = get(defaults, sel_registerName("standardUserDefaults"));
	if (defaults != NULL) {
		set_bool(defaults, sel_registerName("setBool:forKey:"), 0, key);
		say("hakios: Sileo: its Canister search is turned off (it is not reachable here)\n", 73);
	}
}

/*
 * apt-get install, not its simulation (-s...): the one that ends in "Unable to fetch some archives"
 * when Sileo runs it and installs the package when a terminal runs the same command.
 */
static int
apt_install(char *const argv[])
{
	int install = 0;

	if (argv == NULL || argv[0] == NULL || strcmp(argv[0], "apt-get") != 0) {
		return 0;
	}
	for (int i = 1; argv[i] != NULL; i++) {
		if (argv[i][0] == '-' && argv[i][1] == 's') {
			return 0;
		}
		install |= strcmp(argv[i], "install") == 0;
	}
	return install;
}

/*
 * What apt says goes to Sileo, which shows a line of it at most. Run the same apt-get, with the same
 * descriptors, credential and environment, under a shell that first says on the console who it runs
 * as, what lies in apt's archives and what Sileo's index says of the package, and afterwards how apt
 * ended and what the archives hold then. This is how "Unable to fetch some archives" was found: the
 * archives were empty, Sileo's /bin/mv having never run.
 */
static int
spawn_apt_said(pid_t *pid, const posix_spawn_file_actions_t *actions, const posix_spawnattr_t *attr,
    char *const argv[], char *const envp[])
{
	static char script[] =
	    "exec 7>/dev/console; J=/var/jb\n"
	    "echo \"hakios: apt-get runs as $($J/usr/bin/id), in $(pwd)\" >&7\n"
	    "$J/bin/ls -ln $J/var/cache/apt/archives $J/var/lib/apt/sileolists >&7 2>&1\n"
	    "for a in \"$@\"; do case $a in -*|install) ;; *) p=${a%%=*}\n"
	    "  echo \"hakios: $p in sileolists:\" >&7\n"
	    "  $J/usr/bin/grep -h -A30 \"^Package: $p\\$\" $J/var/lib/apt/sileolists/*Packages 2>&1 | $J/usr/bin/head -40 >&7 ;; esac; done\n"
	    "$J/usr/bin/apt-get \"$@\"\n"
	    "s=$?; echo \"hakios: apt-get exits $s; its archives after:\" >&7\n"
	    "$J/bin/ls -ln $J/var/cache/apt/archives >&7 2>&1; exit $s\n";
	char *wrapped[96];
	int k = 0;

	for (int i = 0; envp != NULL && envp[i] != NULL; i++) {
		char line[600];
		int n = snprintf(line, sizeof(line), "hakios: %s: apt-get's environment: %s\n", who, envp[i]);

		say(line, (size_t)(n < (int)sizeof(line) ? n : (int)sizeof(line) - 1));
	}
	wrapped[k++] = "sh";
	wrapped[k++] = "-c";
	wrapped[k++] = script;
	wrapped[k++] = "apt-get";
	for (int i = 1; argv[i] != NULL && k < 95; i++) {
		wrapped[k++] = argv[i];
	}
	wrapped[k] = NULL;
	return posix_spawn(pid, "/var/jb/bin/sh", actions, attr, wrapped, envp);
}

/*
 * Every program the application starts, with its arguments. Sileo does everything to the system by
 * spawning its set-user-ID helper, which execs apt or dpkg; the arguments are the whole question
 * when apt's answer to Sileo differs from apt's answer on the command line.
 */
static int
watched_spawn(pid_t *pid, const char *path, const posix_spawn_file_actions_t *actions,
    const posix_spawnattr_t *attr, char *const argv[], char *const envp[])
{
	char line[1200];
	int n = snprintf(line, sizeof(line), "hakios: %s: (uid %d) spawns %s", who, (int)getuid(),
	    path != NULL ? path : "?");

	for (int i = 0; argv != NULL && argv[i] != NULL && n < (int)sizeof(line) - 40; i++) {
		n += snprintf(line + n, sizeof(line) - (size_t)n, " %s", argv[i]);
	}
	/*
	 * The size of what it is about to move, while the file is still there: apt refuses the
	 * package Sileo puts in its archives ("Unable to fetch some archives") and takes the very
	 * same package when apt itself fetched it, so the first thing to know is whether the file
	 * is whole.
	 */
	if (argv != NULL && argv[0] != NULL && strcmp(argv[0], "mv") == 0 && argv[1] != NULL) {
		struct stat st;

		if (stat(argv[1], &st) == 0) {
			n += snprintf(line + n, sizeof(line) - (size_t)n, " [%lld bytes]", (long long)st.st_size);
		} else {
			n += snprintf(line + n, sizeof(line) - (size_t)n, " [no such file]");
		}
	}
	n += snprintf(line + n, sizeof(line) - (size_t)n, "\n");
	say(line, (size_t)n);
	if (apt_install(argv)) {
		return spawn_apt_said(pid, actions, attr, argv, envp);
	}
	n = posix_spawn(pid, path, actions, attr, argv, envp);
	if (n != 0) {
		char said[300];
		int k = snprintf(said, sizeof(said), "hakios: %s: ... and that spawn failed: %s\n", who, strerror(n));

		say(said, (size_t)(k < (int)sizeof(said) ? k : (int)sizeof(said) - 1));
	}
	return n;
}

/*
 * A file the application moves or copies itself (NSFileManager, under Swift's FileManager), when it
 * fails: from where, to where, and what the error says. Sileo moves each download into place this
 * way, and says only "The operation couldn't be completed. No such file or directory".
 */
static const char *
text_of(id object)
{
	id (*get)(id, SEL) = (id (*)(id, SEL))objc_msgSend;
	const char *(*utf8)(id, SEL) = (const char *(*)(id, SEL))objc_msgSend;
	id text;

	if (object == NULL) {
		return "(nil)";
	}
	text = (class_respondsToSelector(object_getClass(object), sel_registerName("path")) ?
	    get(object, sel_registerName("path")) : get(object, sel_registerName("description")));
	return text != NULL ? utf8(text, sel_registerName("UTF8String")) : "?";
}

static signed char (*move_url)(id, SEL, id, id, id *), (*copy_url)(id, SEL, id, id, id *);
static signed char (*move_path)(id, SEL, id, id, id *), (*copy_path)(id, SEL, id, id, id *);

static signed char
file_said(const char *what, signed char ok, id from, id to, id error)
{
	if (!ok) {
		char line[1400];
		int n = snprintf(line, sizeof(line), "hakios: %s: %s %s -> %s failed: %s\n", who, what, text_of(from),
		    text_of(to), error != NULL ? text_of(error) : "(no error given)");

		say(line, (size_t)(n < (int)sizeof(line) ? n : (int)sizeof(line) - 1));
	}
	return ok;
}

static signed char
watched_move_url(id self, SEL cmd, id from, id to, id *error)
{
	id mine = NULL;
	signed char ok = move_url(self, cmd, from, to, error != NULL ? error : &mine);

	return file_said("moveItemAtURL", ok, from, to, error != NULL ? *error : mine);
}

static signed char
watched_copy_url(id self, SEL cmd, id from, id to, id *error)
{
	id mine = NULL;
	signed char ok = copy_url(self, cmd, from, to, error != NULL ? error : &mine);

	return file_said("copyItemAtURL", ok, from, to, error != NULL ? *error : mine);
}

static signed char
watched_move_path(id self, SEL cmd, id from, id to, id *error)
{
	id mine = NULL;
	signed char ok = move_path(self, cmd, from, to, error != NULL ? error : &mine);

	return file_said("moveItemAtPath", ok, from, to, error != NULL ? *error : mine);
}

static signed char
watched_copy_path(id self, SEL cmd, id from, id to, id *error)
{
	id mine = NULL;
	signed char ok = copy_path(self, cmd, from, to, error != NULL ? error : &mine);

	return file_said("copyItemAtPath", ok, from, to, error != NULL ? *error : mine);
}

__attribute__((used)) static struct {
	const void *ours, *theirs;
} spawn_interpose __attribute__((section("__DATA,__interpose"))) = {
	(const void *)watched_spawn, (const void *)posix_spawn
};

/* Put ours in the place of a method, keeping the one that was there. */
static void
watch(const char *name, const char *selector, IMP ours, void *theirs)
{
	Class class = objc_getClass(name);
	Method method = class != NULL ? class_getInstanceMethod(class, sel_registerName(selector)) : NULL;

	if (method != NULL && *(IMP *)theirs == NULL && method_getImplementation(method) != ours) {
		*(IMP *)theirs = method_setImplementation(method, ours);
	}
}

/*
 * CoreAnimation's 16.7 ms floor, in an application.
 *
 * fb_120=1 was answered for backboardd and SpringBoard only (src/inject.c, src/inject_sb.c); the
 * floor is per bundle, though -- QuartzCore in THIS process reads its own Info.plist through
 * CFBundleGetValueForInfoDictionaryKey -- so scrolling inside Settings, Safari, Music or Files
 * stayed at 60 a second while SpringBoard's animations ran at 120 (tester, TEST3: "120 fps is smooth
 * but not while scrolling"). The port's identity is iPhone10,3, whose application bundles do not
 * carry the key. Answer both spellings with true here too when the boot asked for 120.
 */
static int
fb120_wanted(void)
{
	static int wanted = -1;

	if (wanted < 0) {
		char arguments[4096] = "";
		size_t size = sizeof(arguments) - 1;

		wanted = sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) == 0 &&
		    strstr(arguments, "fb_120=1") != NULL;
	}
	return wanted;
}

static CFTypeRef
fb120_info_value(CFBundleRef bundle, CFStringRef key)
{
	static CFTypeRef (*original)(CFBundleRef, CFStringRef);

	if (original == NULL) {
		original = (CFTypeRef (*)(CFBundleRef, CFStringRef))dlsym(RTLD_NEXT, "CFBundleGetValueForInfoDictionaryKey");
	}
	if (fb120_wanted() && key != NULL &&
	    (CFEqual(key, CFSTR("CADisableMinimumFrameDurationOnPhone")) ||
	     CFEqual(key, CFSTR("CADisableMinimumFrameDuration")))) {
		return kCFBooleanTrue;
	}
	return original != NULL ? original(bundle, key) : NULL;
}

#define HAKIOS_INTERPOSE(replacement, replacee) \
	__attribute__((used)) static struct { const void *replacement; const void *replacee; } \
	_hakios_interpose_##replacee __attribute__((section("__DATA,__interpose"))) = \
	    { (const void *)(uintptr_t) &replacement, (const void *)(uintptr_t) &replacee }

HAKIOS_INTERPOSE(fb120_info_value, CFBundleGetValueForInfoDictionaryKey);

/*
 * Boot-arg t120=1: 120 Hz while a finger is down, in an application.
 *
 * The key above (CADisableMinimumFrameDurationOnPhone) lifts CoreAnimation's 16.7 ms floor, and that
 * is all an application needs on a ProMotion phone. It is not all this port needs: QuartzCore also
 * keeps a frame-rate restriction for a display it does not take for a ProMotion one, and an iPhone
 * X's identity is not. Whatever UIKit asks for -- UIScrollView's update request, a CADisplayLink --
 * it is clamped to the display's "maximum" frames per second, which is 60 for this identity; menu
 * transitions still run at 120 because CoreAnimation's own animation clock is not a display link.
 * (QuartzCore 20F66: the switch names are at 0x1d5b57720, the answer bytes at 0x1e1f6b790, index 119
 * is CA_FORCE_120HZ = 0x1e1f6b807, read at 0x18828b294 and 0x188306184. src/inject.c has the long
 * version.)
 *
 * Two things are done, both under t120=1:
 *   1. the restriction bytes are written in QuartzCore (uuid-checked, string-checked), as in
 *      src/inject.c; and
 *   2. UIScreen's maximumFramesPerSecond answers 120, so UIKit's own range
 *      (CAFrameRateRange/preferredFrameRateRangeMaximum built from it) is not built around 60 in
 *      the first place.
 */
static const unsigned char t120_quartzcore_uuid[16] = {
	0xdc, 0x2d, 0xd4, 0xc1, 0x78, 0x66, 0x34, 0x43, 0x80, 0x50, 0xfc, 0x91, 0x5a, 0x02, 0x04, 0xc1,
};

#define T120_QC_SETTINGS        0x59cf0790UL
#define T120_QC_MARKER          0x31a55bUL      /* 0x18859555b: "CA_FORCE_120HZ" */
#define T120_QC_FORCE_120HZ     119
#define T120_QC_ALL_FRAME_RATES 113
#define T120_QC_RESTRICTION     118
#define T120_QC_FLOOR           0x54cc4e28UL   /* 0x1dcf3fe28: the cached answer of
                                                     CADisableMinimumFrameDurationOnPhone */

/* Same extra switches as src/inject.c: 16 CA_ALWAYS_RENDER (0x1e1f6b7a0), 53
 * CA_DISABLE_DISPLAY_IDLE (0x1e1f6b7c5), 114/115 the arbitration and its log (0x1e1f6b802/3),
 * 124 CA_VELOCITY_FRAME_RATE_UNCONSTRAINED (0x1e1f6b80c). */
#define T120_QC_ALWAYS_RENDER   16
#define T120_QC_DISABLE_IDLE    53
#define T120_QC_FR_ARBITRATION  114
#define T120_QC_FR_PRINT        115
#define T120_QC_VELOCITY_FREE   124
#define T120_QC_REDUCED_VSYNC   116
#define T120_QC_DISABLE_VEL     125

static void
sayf(const char *format, ...)
{
	char line[400];
	va_list arguments;
	int n;

	va_start(arguments, format);
	n = vsnprintf(line, sizeof(line), format, arguments);
	va_end(arguments);
	if (n > 0) {
		say(line, (size_t)(n < (int)sizeof(line) ? n : (int)sizeof(line) - 1));
	}
}

static int
t120_wanted(void)
{
	static int wanted = -1;

	if (wanted < 0) {
		char arguments[4096] = "";
		size_t size = sizeof(arguments) - 1;

		wanted = sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) == 0 &&
		    strstr(arguments, "t120=1") != NULL;
	}
	return wanted;
}

static int
t120_switch(const char *name)
{
	char arguments[4096] = "";
	char wanted[32];
	size_t size = sizeof(arguments) - 1;

	if (!t120_wanted() || snprintf(wanted, sizeof(wanted), "%s=1", name) >= (int)sizeof(wanted)) {
		return 0;
	}
	if (sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) != 0) {
		return 0;
	}
	return strstr(arguments, wanted) != NULL;
}

static const struct mach_header_64 *
t120_image(const unsigned char uuid[16])
{
	for (uint32_t i = 0; i < _dyld_image_count(); i++) {
		const struct mach_header_64 *header = (const struct mach_header_64 *)_dyld_get_image_header(i);
		const unsigned char *command;

		if (header == NULL || header->magic != MH_MAGIC_64) {
			continue;
		}
		command = (const unsigned char *)(header + 1);
		for (uint32_t c = 0; c < header->ncmds; c++) {
			const struct load_command *lc = (const struct load_command *)command;

			if (lc->cmdsize < sizeof(*lc)) {
				break;
			}
			if (lc->cmd == LC_UUID && memcmp(((const struct uuid_command *)lc)->uuid, uuid, 16) == 0) {
				return header;
			}
			command += lc->cmdsize;
		}
	}
	return NULL;
}

static void
t120_poke(void)
{
	const struct mach_header_64 *quartzcore;
	volatile unsigned char *settings, *floor;

	if (!t120_wanted()) {
		return;
	}
	quartzcore = t120_image(t120_quartzcore_uuid);
	if (quartzcore == NULL) {
		return;
	}
	if (memcmp((const char *)quartzcore + T120_QC_MARKER, "CA_FORCE_120HZ", 14) != 0) {
		sayf("hakios: %s: t120=1: QuartzCore at %p has no CA_FORCE_120HZ where 20F66 has it; left alone\n", who,
		    quartzcore);
		return;
	}
	settings = (volatile unsigned char *)quartzcore + T120_QC_SETTINGS;
	{
		int slevel = t120s_enabled();
		unsigned char want_all = slevel >= 2 ? 0 : 1;
		unsigned char want_f120 = slevel >= 3 ? 0 : 1;
		unsigned char want_disvel = slevel >= 3 ? 1 : settings[T120_QC_DISABLE_VEL];
		unsigned char want_redvs = slevel >= 3 ? 0 : settings[T120_QC_REDUCED_VSYNC];
		if (settings[T120_QC_FORCE_120HZ] != want_f120 || settings[T120_QC_RESTRICTION] != 0 ||
		    settings[T120_QC_ALL_FRAME_RATES] != want_all ||
		    settings[T120_QC_DISABLE_VEL] != want_disvel ||
		    settings[T120_QC_REDUCED_VSYNC] != want_redvs) {
			settings[T120_QC_FORCE_120HZ] = want_f120;
			settings[T120_QC_ALL_FRAME_RATES] = want_all;
			settings[T120_QC_RESTRICTION] = 0;
			settings[T120_QC_DISABLE_VEL] = want_disvel;
			settings[T120_QC_REDUCED_VSYNC] = want_redvs;
			sayf("hakios: %s: t120=1: QuartzCore settings (CA_FORCE_120HZ=%u, "
			    "CA_ENABLE_ALL_FRAME_RATES=%u, CA_DISABLE_VELOCITY_TRACKING=%u, CA_ENABLE_HIGH_FRAME_RATE_RESTRICTION=0)\n",
			    who, want_f120, want_all, want_disvel);
		}
	}
	floor = (volatile unsigned char *)quartzcore + T120_QC_FLOOR;
	if (*floor == 0) {
		*floor = 1;
		sayf("hakios: %s: t120=1: CADisableMinimumFrameDurationOnPhone's cached answer is 1 (byte %p)\n", who,
		    floor);
	}
	if (t120_switch("t120_idle") && settings[T120_QC_DISABLE_IDLE] != 1) {
		settings[T120_QC_DISABLE_IDLE] = 1;
		sayf("hakios: %s: t120_idle=1: CA_DISABLE_DISPLAY_IDLE=1 (the display no longer drops to its "
		    "idle rate)\n", who);
	}
	if (t120_switch("t120_vel") && settings[T120_QC_VELOCITY_FREE] != 1) {
		settings[T120_QC_VELOCITY_FREE] = 1;
		sayf("hakios: %s: t120_vel=1: CA_VELOCITY_FRAME_RATE_UNCONSTRAINED=1 (velocity no longer "
		    "lowers the frame rate)\n", who);
	}
	if (t120_switch("t120_always") && settings[T120_QC_ALWAYS_RENDER] != 1) {
		settings[T120_QC_ALWAYS_RENDER] = 1;
		sayf("hakios: %s: t120_always=1: CA_ALWAYS_RENDER=1 (a frame every refresh)\n", who);
	}
	if (t120_switch("t120_frlog") &&
	    (settings[T120_QC_FR_ARBITRATION] != 1 || settings[T120_QC_FR_PRINT] != 1)) {
		settings[T120_QC_FR_ARBITRATION] = 1;
		settings[T120_QC_FR_PRINT] = 1;
		sayf("hakios: %s: t120_frlog=1: CA_ENABLE_FRAME_RATE_ARBITRATION=1, "
		    "CA_PRINT_FRAME_RATE_ARBITRATION=1\n", who);
	}
}

/* +[UIScreen maximumFramesPerSecond] (UIKitCore) and its private spelling, both answered 120. */
static long
t120_maximum_frames(id self, SEL selector)
{
	(void)self;
	(void)selector;
	return 120;
}

static void
t120_answer_screen_rate(const char *class_name, const char *selector)
{
	Class cls = objc_getClass(class_name);
	Method method = cls != NULL ? class_getInstanceMethod(cls, sel_registerName(selector)) : NULL;

	if (method == NULL || method_getImplementation(method) == (IMP)t120_maximum_frames) {
		return;
	}
	method_setImplementation(method, (IMP)t120_maximum_frames);
	sayf("hakios: %s: t120=1: -[%s %s] answers 120\n", who, class_name, selector);
}

/*
 * Boot-arg t120_link=N (with t120=1): what an application asks a display link for, and what it is
 * answered.
 *
 * t120=1 lifts QuartzCore's frame-rate restriction and makes UIScreen answer 120, and SpringBoard's
 * own animations then run at 119 a second on this port (TEST9: 597 frames in 5004 ms, 576 of 597
 * intervals under 10 ms). Scrolling in an application does not: 60 to 74 (TEST9: 346 frames in
 * 5000 ms while the framebuffer driver, GPU fence and copy together, was busy less than half of
 * every frame -- the frames were not asked for, they were not held up). What is left to look at is
 * the rate the application asks its own display link for, so this says it and, when told to, answers
 * it with the display's:
 *
 *   1: say the first 8 requests of a process, change nothing (the measurement);
 *   2: and give a scroll view's link 120 where it asked for 60 or more (UIScrollView, UITableView,
 *      UICollectionView, WKScrollView: the target's class name has "ScrollView" in it);
 *   3: and every link that asked for 60 or more, scroll view or not.
 *
 * A link that asked for less than 60 (a 30 or a 24 fps animation) is left alone at every level: the
 * point is the scroll, not to make everything in the system cost what 120 costs in heat and power.
 * The five-second "the frames that came late ... neither" line in the kernel says whether this is
 * even the right place: those are the frames nothing in the driver or the GPU delayed.
 */
typedef struct { float minimum, maximum, preferred; } t120_range;

static void (*link_rate_original)(id, SEL, long);
static void (*link_range_original)(id, SEL, t120_range);
static void (*link_run_original)(id, SEL, id, id);
static id    (*link_factory_original)(id, SEL, id, SEL);
static int   t120_link_said;
static unsigned t120_link_changed;      /* links whose rate this raised, for the next 5 s line's sake */

#define T120_LINKS      64
static struct { id link; unsigned char scroll; char name[48]; } t120_link_table[T120_LINKS];
static unsigned t120_link_next;

static int
t120_link_level(void)
{
	static int level = -1;

	if (level < 0) {
		char arguments[4096] = "";
		size_t size = sizeof(arguments) - 1;

		level = 0;
		if (sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) == 0) {
			const char *at = strstr(arguments, "t120_link=");

			if (at != NULL && at[10] >= '1' && at[10] <= '5') {
				level = at[10] - '0';
			}
		}
		if (level != 0) {
			sayf("hakios: %s: t120_link=%d: display links %s\n", who, level,
			    level == 1 ? "are to be said, not changed" :
			    level == 2 ? "of scroll views are answered 120 where they asked for 60 or more" :
			    level == 3 ? "are answered 120 where they asked for 60 or more" :
			    level == 4 ? "are answered 120, whatever they asked" :
			    "are answered 120, whatever they asked, at the run loop too");
		}
	}
	return level;
}

/*
 * Is the link's target a scroll? TEST11 had 205 range requests of 48..120 preferred 0 from Files
 * and NOT ONE target whose class had "ScrollView" in it: the object that owns the link is the
 * animation, not the view (UIKitCore has UIScrollAnimation and UIScrollViewScrollAnimation).
 */
static int
t120_scroll_class(id target)
{
	for (Class cls = target != nil ? object_getClass(target) : Nil; cls != Nil; cls = class_getSuperclass(cls)) {
		const char *name = class_getName(cls);

		if (name == NULL) {
			continue;
		}
		if (strstr(name, "ScrollView") != NULL || strcmp(name, "UIScrollAnimation") == 0 ||
		    strstr(name, "ScrollAnimation") != NULL || strstr(name, "DisplayLinkScroll") != NULL ||
		    strstr(name, "Deceleration") != NULL) {
			return 1;
		}
	}
	return 0;
}

static const char *
t120_class_name(id target)
{
	Class cls = target != nil ? object_getClass(target) : Nil;
	const char *name = cls != Nil ? class_getName(cls) : NULL;

	return name != NULL ? name : "?";
}

static void
t120_link_remember(id link, id target)
{
	const char *name;

	if (link == nil) {
		return;
	}
	name = t120_class_name(target);
	t120_link_next = (t120_link_next + 1) % T120_LINKS;
	t120_link_table[t120_link_next].link = link;
	t120_link_table[t120_link_next].scroll = (unsigned char) t120_scroll_class(target);
	snprintf(t120_link_table[t120_link_next].name, sizeof(t120_link_table[t120_link_next].name), "%s", name);
}

/* 1 = a scroll view's, 0 = somebody else's, -1 = not seen being made (no factory call) */
static int
t120_link_scroll(id link)
{
	for (unsigned i = 0; i < T120_LINKS; i++) {
		if (t120_link_table[i].link == link) {
			return t120_link_table[i].scroll;
		}
	}
	return -1;
}

static const char *
t120_link_name(id link)
{
	for (unsigned i = 0; i < T120_LINKS; i++) {
		if (t120_link_table[i].link == link) {
			return t120_link_table[i].name;
		}
	}
	return "not seen being made";
}

/* +[CADisplayLink displayLinkWithTarget:selector:]: remember what the link was made for. */
static id
t120_link_factory(id self, SEL cmd, id target, SEL selector)
{
	id link = link_factory_original != NULL ? link_factory_original(self, cmd, target, selector) : nil;

	t120_link_remember(link, target);
	return link;
}

static void
t120_link_say(id link, const char *what, const char *asked, const char *answered)
{
	int scroll = t120_link_scroll(link);

	if (t120_link_said >= 8) {
		return;
	}
	t120_link_said++;
	sayf("hakios: %s: t120_link: %s%s [%s]: %s -> %s\n", who, what,
	    scroll == 1 ? " on a scroll view's link" : scroll == 0 ? " on another link" : "",
	    t120_link_name(link), asked, answered);
}

/*
 * Should this request be answered 120? Levels:
 *   2  a scroll view's link            3  every link that asked for 60 or more
 *   4  every link, whatever it asked   5  the same, at addToRunLoop:forMode: as well
 * A preferred of 0 means "the system chooses". TEST11's Files links were 48..120 preferred 0 and
 * the old test (preferred >= 60) skipped exactly those, which is why the level 3 knob did nothing.
 */
static int
t120_link_raise(int level, int scroll, float preferred)
{
	if (preferred >= 120.0f) {
		return 0;
	}
	if (level >= 4) {
		return 1;
	}
	if (level == 2) {
		return scroll == 1 && (preferred >= 60.0f || preferred == 0.0f);
	}
	if (level >= 3) {
		return preferred >= 60.0f || preferred == 0.0f;
	}
	return 0;
}

static void
t120_link_rate(id self, SEL cmd, long rate)
{
	int level = t120_link_level();
	int scroll = t120_link_scroll(self);
	long wanted = rate;
	char asked[48], answered[48];

	if (level != 0 && rate > 0 && rate < 120 && t120_link_raise(level, scroll, (float)rate)) {
		wanted = 120;
		t120_link_changed++;
	}
	if (level != 0) {
		snprintf(asked, sizeof(asked), "setPreferredFramesPerSecond: %ld a second", rate);
		snprintf(answered, sizeof(answered), "%ld a second", wanted);
		t120_link_say(self, "the rate", asked, answered);
	}
	if (link_rate_original != NULL) {
		link_rate_original(self, cmd, wanted);
	}
}

static void
t120_link_range(id self, SEL cmd, t120_range range)
{
	int level = t120_link_level();
	int scroll = t120_link_scroll(self);
	t120_range wanted = range;
	char asked[64], answered[64];

	if (level != 0 && t120_link_raise(level, scroll, range.preferred) &&
	    (range.maximum >= 60.0f || range.maximum == 0.0f)) {
		wanted.minimum = range.minimum < 120.0f ? range.minimum : 120.0f;
		wanted.maximum = 120.0f;
		wanted.preferred = 120.0f;
		t120_link_changed++;
	}
	if (level != 0) {
		snprintf(asked, sizeof(asked), "the range %g..%g, preferred %g", range.minimum, range.maximum, range.preferred);
		snprintf(answered, sizeof(answered), "%g..%g, preferred %g", wanted.minimum, wanted.maximum, wanted.preferred);
		t120_link_say(self, "the range", asked, answered);
	}
	if (link_range_original != NULL) {
		link_range_original(self, cmd, wanted);
	}
}

/*
 * -[CADisplayLink addToRunLoop:forMode:], level 5: the rate is forced here as well, so a link made
 * before this library was loaded (TEST11 had 114 rate requests whose factory had not been seen,
 * "the rate:" without "on another link") is caught too.
 */
static void
t120_link_run(id self, SEL cmd, id runloop, id mode)
{
	int level = t120_link_level();

	if (level >= 5) {
		t120_range range = { 120.0f, 120.0f, 120.0f };
		char answered[48];

		snprintf(answered, sizeof(answered), "the range %g..%g, preferred %g", range.minimum, range.maximum, range.preferred);
		t120_link_say(self, "at the run loop", "as it was", answered);
		if (link_range_original != NULL) {
			link_range_original(self, sel_registerName("setPreferredFrameRateRange:"), range);
		}
		if (link_rate_original != NULL) {
			link_rate_original(self, sel_registerName("setPreferredFramesPerSecond:"), 120);
		}
	}
	if (link_run_original != NULL) {
		link_run_original(self, cmd, runloop, mode);
	}
}

/* The class method; watch() below is for the instance ones. */
static void
t120_watch_class(const char *name, const char *selector, IMP ours, void *theirs)
{
	Class cls = objc_getClass(name);
	Method method = cls != NULL ? class_getClassMethod(cls, sel_registerName(selector)) : NULL;

	if (method != NULL && method_getImplementation(method) != ours) {
		*(IMP *)theirs = method_setImplementation(method, ours);
	}
}

/* Idempotent: called at the start and again after the process has settled (QuartzCore may be later). */
static void
t120_links(void)
{
	static int missing;

	if (t120_link_level() == 0) {
		return;
	}
	t120_watch_class("CADisplayLink", "displayLinkWithTarget:selector:", (IMP)t120_link_factory, &link_factory_original);
	watch("CADisplayLink", "setPreferredFramesPerSecond:", (IMP)t120_link_rate, &link_rate_original);
	watch("CADisplayLink", "setPreferredFrameRateRange:", (IMP)t120_link_range, &link_range_original);
	watch("CADisplayLink", "addToRunLoop:forMode:", (IMP)t120_link_run, &link_run_original);
	if (!missing && link_factory_original == NULL && link_rate_original == NULL && link_range_original == NULL) {
		missing = 1;
		sayf("hakios: %s: t120_link: CADisplayLink has none of the three where this was written for; left alone\n", who);
	}
}

/*
 * Boot-arg t120_touch=1 (with t120=1): how many events reach the application, and how often.
 * The kernel's "tl: p" lines say the digitizer delivered 220-230 a second during TEST11's drags;
 * this is the other end of the same path, so a coalescing to 60 or 30 a second would show here as
 * a number well below the kernel's. A line every five seconds with events in it.
 */
static void (*app_send_event_original)(id, SEL, id);
static unsigned long long t120_touch_start, t120_touch_count, t120_touch_last;

static unsigned long long
t120_now_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (unsigned long long)ts.tv_sec * 1000000000ull + (unsigned long long)ts.tv_nsec;
}

static void
t120_send_event(id self, SEL cmd, id event)
{
	unsigned long long now = t120_now_ns();

	if (t120_touch_start == 0) {
		t120_touch_start = now;
	}
	t120_touch_count++;
	t120_touch_last = now;
	if (now - t120_touch_start >= 5000000000ull) {
		unsigned long long ms = (now - t120_touch_start) / 1000000ull;

		sayf("hakios: %s: t120_touch: %llu events in %llu ms (%llu a second), the last one %llu ms ago\n",
		    who, t120_touch_count, ms, t120_touch_count * 1000ull / ms,
		    (now - t120_touch_last) / 1000000ull);
		t120_touch_count = 0;
		t120_touch_start = now;
	}
	if (app_send_event_original != NULL) {
		app_send_event_original(self, cmd, event);
	}
}

static void
t120_touch_setup(void)
{
	if (t120_switch("t120_touch")) {
		watch("UIApplication", "sendEvent:", (IMP)t120_send_event, &app_send_event_original);
	}
}

static void
t120_again(void)
{
	t120_poke();
	t120_answer_screen_rate("UIScreen", "maximumFramesPerSecond");
	t120_answer_screen_rate("UIScreen", "_maximumFramesPerSecond");
	t120_answer_screen_rate("CADisplay", "maximumFramesPerSecond");
	if (t120s_enabled()) {
		t120s_install(0);
	} else {
		t120_links();
		t120_touch_setup();
	}
}

static void
t120_setup(void)
{
	if (!t120_wanted()) {
		return;
	}
	setenv("CA_FORCE_120HZ", t120s_enabled() >= 3 ? "0" : "1", 1);
	setenv("CA_ENABLE_ALL_FRAME_RATES", t120s_enabled() >= 2 ? "0" : "1", 1);
	if (t120s_enabled() >= 3) {
		setenv("CA_DISABLE_VELOCITY_TRACKING", "1", 1);
		setenv("CA_ENABLE_REDUCED_SERVER_VSYNC_RENDER", "0", 1);
	}
	setenv("CA_ENABLE_HIGH_FRAME_RATE_RESTRICTION", "0", 1);
	if (t120_switch("t120_idle")) {
		setenv("CA_DISABLE_DISPLAY_IDLE", "1", 1);
	}
	if (t120_switch("t120_vel")) {
		setenv("CA_VELOCITY_FRAME_RATE_UNCONSTRAINED", "1", 1);
	}
	if (t120_switch("t120_always")) {
		setenv("CA_ALWAYS_RENDER", "1", 1);
	}
	if (t120_switch("t120_frlog")) {
		setenv("CA_ENABLE_FRAME_RATE_ARBITRATION", "1", 1);
		setenv("CA_PRINT_FRAME_RATE_ARBITRATION", "1", 1);
	}
	t120_again();
	/* UIKit is loaded before us in an application, but not necessarily in every program this
	 * library ends up in; so the answer is put in again after the process has settled. */
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC), dispatch_get_global_queue(0, 0), ^{
		t120_again();
	});
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC), dispatch_get_global_queue(0, 0), ^{
		t120_again();
	});
}


/*
 * Music (mus1j): what its model layer gets for our songs. In music_import's own process MPModelLibraryRequest loads every
 * song's title, duration, explicit 0, video 0 (run mus1i, model-1.txt); in Music the album rows are empty, "0 минут", and
 * MediaPlaybackCore asks for explicit-content authorization -- which -[MPCExplicitContentAuthorizationManager
 * isItemAuthorized:shouldAskForAuthorization:] does only when [[genericObject song] isExplicitSong] is YES or the song has
 * video (20F66, 0x1ebaab1dc). So, in Music itself: every model request it makes and what comes back (kind, properties,
 * filtering, the library; the answer's error and items, with which of their properties loaded), that authorization
 * check with the song it looked at, and the same songs request as music_import's, 8 s and 45 s after the start. Read only.
 */
extern void *_Block_copy(const void *);

static const char *
music_text(id object, char *buffer, size_t size)
{
	CFStringRef d = object != NULL ? (CFStringRef)((id (*)(id, SEL))objc_msgSend)(object, sel_registerName("description")) : NULL;

	buffer[0] = 0;
	if (d == NULL || !CFStringGetCString(d, buffer, (CFIndex)size, kCFStringEncodingUTF8)) {
		snprintf(buffer, size, "%s", object != NULL ? "(not text)" : "(nil)");
	}
	for (char *c = buffer; *c; c++) {
		if (*c == '\n') *c = ' ';
	}
	return buffer;
}

static id
key_named(const char *symbol)
{
	id *slot = (id *)dlsym(RTLD_DEFAULT, symbol);

	return slot != NULL ? *slot : NULL;
}

static int
responds(id object, const char *selector)
{
	return object != NULL && class_respondsToSelector(object_getClass(object), sel_registerName(selector));
}

/* a song's loaded properties and values, as a line */
static void
say_song(const char *what, id song)
{
	static const char *const keys[4][2] = {
		{ "MPModelPropertySongTitle", "title" }, { "MPModelPropertySongDuration", "duration" },
		{ "MPModelPropertySongExplicit", "isExplicitSong" }, { "MPModelPropertySongHasVideo", "hasVideo" },
	};
	char line[1400], value[300];
	int k = snprintf(line, sizeof(line), "hakios: Music: %s: %s;", what, music_text(song, value, 200));

	for (int i = 0; i < 4 && song != NULL; i++) {
		id key = key_named(keys[i][0]);
		int loaded = key != NULL && responds(song, "hasLoadedValueForKey:") &&
		    ((BOOL (*)(id, SEL, id))objc_msgSend)(song, sel_registerName("hasLoadedValueForKey:"), key);

		if (!loaded) {
			k += snprintf(line + k, sizeof(line) - (size_t)k, " %s NOT LOADED;", keys[i][1]);
		} else if (i == 0) {
			k += snprintf(line + k, sizeof(line) - (size_t)k, " title \"%s\";",
			    music_text(((id (*)(id, SEL))objc_msgSend)(song, sel_registerName("title")), value, 120));
		} else if (i == 1) {
			k += snprintf(line + k, sizeof(line) - (size_t)k, " duration %.1f;",
			    ((double (*)(id, SEL))objc_msgSend)(song, sel_registerName("duration")));
		} else {
			k += snprintf(line + k, sizeof(line) - (size_t)k, " %s %d;", keys[i][1],
			    (int)((BOOL (*)(id, SEL))objc_msgSend)(song, sel_registerName(keys[i][1])));
		}
		if (k >= (int)sizeof(line) - 80) break;
	}
	line[k < (int)sizeof(line) - 1 ? k : (int)sizeof(line) - 2] = 0;
	strlcat(line, "\n", sizeof(line));
	say(line, strlen(line));
}

/* a model response: error, how many, and the first few objects (songs with their properties) */
static void
say_response(int n, id response, id error)
{
	char line[1200], a[500], b[300];
	id results = response != NULL && responds(response, "results") ?
	    ((id (*)(id, SEL))objc_msgSend)(response, sel_registerName("results")) : NULL;
	id items = results != NULL && responds(results, "allItems") ?
	    ((id (*)(id, SEL))objc_msgSend)(results, sel_registerName("allItems")) : NULL;
	long count = items != NULL ? (long)CFArrayGetCount((CFArrayRef)items) : -1;
	int k = snprintf(line, sizeof(line), "hakios: Music: model request %d answered: error %s; %ld object(s)\n", n,
	    music_text(error, a, 400), count);

	say(line, (size_t)k);
	for (long i = 0; i < count && i < 6; i++) {
		id item = (id)CFArrayGetValueAtIndex((CFArrayRef)items, i);

		if (responds(item, "isExplicitSong")) {
			snprintf(b, sizeof(b), "model request %d song %ld", n, i);
			say_song(b, item);
		} else {
			k = snprintf(line, sizeof(line), "hakios: Music: model request %d object %ld: %s\n", n, i, music_text(item, a, 400));
			say(line, (size_t)k);
		}
	}
}

/* a property set, whole: its properties and, for each relationship, the related kind's set again (mus1k) */
static void
set_text(id set, char *out, size_t size, int depth)
{
	id properties = responds(set, "properties") ? ((id (*)(id, SEL))objc_msgSend)(set, sel_registerName("properties")) : NULL;
	id relationships = responds(set, "relationships") ?
	    ((id (*)(id, SEL))objc_msgSend)(set, sel_registerName("relationships")) : NULL;
	char value[200];

	strlcat(out, "{", size);
	if (properties != NULL) {
		id all = ((id (*)(id, SEL))objc_msgSend)(properties, sel_registerName("allObjects"));
		CFIndex n = all != NULL ? CFArrayGetCount((CFArrayRef)all) : 0;

		for (CFIndex i = 0; i < n; i++) {
			strlcat(out, i ? " " : "", size);
			strlcat(out, music_text((id)CFArrayGetValueAtIndex((CFArrayRef)all, i), value, sizeof(value)), size);
		}
	}
	if (relationships != NULL && depth < 3) {
		CFIndex n = CFDictionaryGetCount((CFDictionaryRef)relationships);
		const void **keys = n > 0 ? calloc((size_t)n, sizeof(*keys)) : NULL, **values = n > 0 ? calloc((size_t)n, sizeof(*values)) : NULL;

		if (keys != NULL && values != NULL) {
			CFDictionaryGetKeysAndValues((CFDictionaryRef)relationships, keys, values);
			for (CFIndex i = 0; i < n; i++) {
				strlcat(out, " ", size);
				strlcat(out, music_text((id)keys[i], value, sizeof(value)), size);
				strlcat(out, "->", size);
				set_text((id)values[i], out, size, depth + 1);
			}
		}
		free(keys);
		free(values);
	}
	strlcat(out, "}", size);
}

/*
 * mus1k: the SQL Music's ML3 runs, as text -- -[ML3DatabaseConnection _internalExecuteQuery:withParameters:limitProperty:
 * limitValue:] and _prepareStatement:error: get it (MusicLibrary, 20F66); the SELECTs that name the item table, the first
 * 100, up to 600 characters each. None at all would mean Music's queries run in medialibraryd, not here.
 */
static id (*prepare_statement)(id, SEL, id, id *);
static id (*internal_query)(id, SEL, id, id, id, long long);
static int statements_said;
static unsigned long last_said;

static void
say_sql(const char *tag, id sql, int prepared)
{
	char text[720], line[800];
	CFIndex length, used = 0;
	unsigned long hash = 5381;
	int k;

	if (statements_said >= 100 || sql == NULL || CFGetTypeID((CFTypeRef)sql) != CFStringGetTypeID()) return;
	length = CFStringGetLength((CFStringRef)sql);
	CFStringGetBytes((CFStringRef)sql, CFRangeMake(0, length < 600 ? length : 600), kCFStringEncodingUTF8, '?', false,
	    (UInt8 *)text, (CFIndex)sizeof(text) - 1, &used);
	text[used] = 0;
	if (strncasecmp(text, "SELECT", 6) != 0 || strstr(text, "item") == NULL) return;
	for (const char *c = text; *c; c++) hash = hash * 33 + (unsigned char)*c;
	if (hash == last_said) return;          /* the same statement through both doors */
	last_said = hash;
	k = snprintf(line, sizeof(line), "hakios: Music: SQL %d %s%s: %s\n", ++statements_said, tag,
	    prepared ? "" : " (NOT PREPARED)", text);
	say(line, (size_t)(k < (int)sizeof(line) ? k : (int)sizeof(line) - 1));
}

static id
watched_prepare_statement(id self, SEL cmd, id sql, id *error)
{
	id statement = prepare_statement(self, cmd, sql, error);

	say_sql("prepare", sql, statement != NULL);
	return statement;
}

static id
watched_internal_query(id self, SEL cmd, id sql, id parameters, id limit_property, long long limit_value)
{
	say_sql("query", sql, 1);
	return internal_query(self, cmd, sql, parameters, limit_property, limit_value);
}

static id (*new_operation)(id, SEL, id);
static int requests_said;

static id
watched_new_operation(id self, SEL cmd, id handler)
{
	char line[1600], kind[400], props[600], library[200];
	int n = ++requests_said;
	void (^theirs)(id, id) = handler != NULL ? (void (^)(id, id))_Block_copy(handler) : NULL;

	if (n <= 60) {
		int k = snprintf(line, sizeof(line), "hakios: Music: model request %d: kind %s; properties %s; filtering %lu; "
		    "library %s\n", n,
		    music_text(responds(self, "itemKind") ? ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("itemKind")) : NULL,
		        kind, 380),
		    music_text(responds(self, "itemProperties") ?
		        ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("itemProperties")) : NULL, props, 580),
		    responds(self, "filteringOptions") ?
		        ((unsigned long (*)(id, SEL))objc_msgSend)(self, sel_registerName("filteringOptions")) : 0UL,
		    music_text(responds(self, "mediaLibrary") ?
		        ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("mediaLibrary")) : NULL, library, 180));
		say(line, (size_t)(k < (int)sizeof(line) ? k : (int)sizeof(line) - 1));
		{
			char whole[3000];
			char a[400], b[400], c[400];

			whole[0] = 0;
			set_text(responds(self, "itemProperties") ?
			    ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("itemProperties")) : NULL, whole, sizeof(whole), 0);
			k = snprintf(line, sizeof(line), "hakios: Music: model request %d: the set %s\n", n, whole);
			say(line, (size_t)(k < (int)sizeof(line) ? k : (int)sizeof(line) - 1));
			if (strlen(whole) > sizeof(line) - 80) {
				say("hakios: Music:   (the set, whole) ", 34);
				say(whole, strlen(whole));
				say("\n", 1);
			}
			k = snprintf(line, sizeof(line), "hakios: Music: model request %d: scoped %s; allowed %s; item filters %s\n", n,
			    music_text(responds(self, "scopedContainers") ?
			        ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("scopedContainers")) : NULL, a, 380),
			    music_text(responds(self, "allowedItemIdentifiers") ?
			        ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("allowedItemIdentifiers")) : NULL, b, 380),
			    music_text(responds(self, "itemPropertyFilters") ?
			        ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("itemPropertyFilters")) : NULL, c, 380));
			say(line, (size_t)(k < (int)sizeof(line) ? k : (int)sizeof(line) - 1));
		}
	}
	if (theirs == NULL) return new_operation(self, cmd, handler);
	return new_operation(self, cmd, (id)_Block_copy(^(id response, id error) {
		if (n <= 60) say_response(n, response, error);
		theirs(response, error);
	}));
}

static BOOL (*authorized)(id, SEL, id, BOOL);

static BOOL
watched_authorized(id self, SEL cmd, id item, BOOL ask)
{
	char line[900], a[600];
	BOOL answer;
	id generic = responds(item, "genericObject") ?
	    ((id (*)(id, SEL))objc_msgSend)(item, sel_registerName("genericObject")) : NULL;
	id song = responds(generic, "song") ? ((id (*)(id, SEL))objc_msgSend)(generic, sel_registerName("song")) : NULL;
	int k = snprintf(line, sizeof(line), "hakios: Music: explicit-content check (ask %d) of %s\n", (int)ask,
	    music_text(item, a, 500));

	say(line, (size_t)k);
	say_song("  its song", song);
	answer = authorized(self, cmd, item, ask);
	k = snprintf(line, sizeof(line), "hakios: Music: explicit-content check: %s\n", answer ? "authorized" : "NOT authorized");
	say(line, (size_t)k);
	return answer;
}

/* music_import --model's request, from inside Music */
static void
own_request(int when)
{
	Class request_class = objc_getClass("MPModelLibraryRequest"), song_class = objc_getClass("MPModelSong");
	Class set_class = objc_getClass("MPPropertySet"), library_class = objc_getClass("MPMediaLibrary");
	const void *keys[4] = { key_named("MPModelPropertySongTitle"), key_named("MPModelPropertySongDuration"),
	    key_named("MPModelPropertySongExplicit"), key_named("MPModelPropertySongHasVideo") };
	id request, kind, set;
	CFArrayRef list;
	int n = 1000 + when;

	if (request_class == NULL || song_class == NULL || set_class == NULL || library_class == NULL || keys[0] == NULL) {
		const char *text = "hakios: Music: own model request: MediaPlayer's classes are not here\n";

		say(text, strlen(text));
		return;
	}
	list = CFArrayCreate(NULL, keys, 4, &kCFTypeArrayCallBacks);
	request = ((id (*)(id, SEL))objc_msgSend)(((id (*)(id, SEL))objc_msgSend)((id)request_class, sel_registerName("alloc")),
	    sel_registerName("init"));
	kind = ((id (*)(id, SEL, unsigned long))objc_msgSend)((id)song_class, sel_registerName("kindWithVariants:"), 1UL);
	set = ((id (*)(id, SEL, id))objc_msgSend)((id)set_class, sel_registerName("propertySetWithProperties:"), (id)list);
	((void (*)(id, SEL, id))objc_msgSend)(request, sel_registerName("setItemKind:"), kind);
	((void (*)(id, SEL, id))objc_msgSend)(request, sel_registerName("setItemProperties:"), set);
	((void (*)(id, SEL, id))objc_msgSend)(request, sel_registerName("setMediaLibrary:"),
	    ((id (*)(id, SEL))objc_msgSend)((id)library_class, sel_registerName("defaultMediaLibrary")));
	((void (*)(id, SEL, id))objc_msgSend)(request, sel_registerName("performWithResponseHandler:"),
	    (id)_Block_copy(^(id response, id error) { say_response(n, response, error); }));
	CFRelease(list);
}


/*
 * mus1n: what the player makes of the file. mus1m: a tap on the song's row put "Тестовый сигнал 440 Гц" in the queue and
 * the system player said "playing, at 30.0 s" at once -- the end of a 30 s song -- then stopped, and no audio was
 * opened at all (no hakios-audio/vayu-audio line after the tap). So: every AVPlayerItem Music's player gets (its
 * asset), each item's status and error a moment later, its forward end time if one is set, and AVFoundation's item
 * notifications (failed to play to the end, played to the end, a new error log entry -- with the log's events, stalled).
 */
typedef struct { long long value; int timescale; unsigned flags; long long epoch; } hk_time;

static void
say_item(const char *what, id item)
{
	char line[1500], a[500], b[400], c[400];
	id asset = responds(item, "asset") ? ((id (*)(id, SEL))objc_msgSend)(item, sel_registerName("asset")) : NULL;
	id url = responds(asset, "URL") ? ((id (*)(id, SEL))objc_msgSend)(asset, sel_registerName("URL")) : NULL;
	id error = responds(item, "error") ? ((id (*)(id, SEL))objc_msgSend)(item, sel_registerName("error")) : NULL;
	long status = responds(item, "status") ? (long)((long (*)(id, SEL))objc_msgSend)(item, sel_registerName("status")) : -1;
	id log = responds(item, "errorLog") ? ((id (*)(id, SEL))objc_msgSend)(item, sel_registerName("errorLog")) : NULL;
	id events = responds(log, "events") ? ((id (*)(id, SEL))objc_msgSend)(log, sel_registerName("events")) : NULL;
	int k = snprintf(line, sizeof(line), "hakios: Music: %s: item %p, status %ld (0 unknown, 1 ready, 2 FAILED), asset %s; "
	    "error %s; error log %s\n", what, (void *)item, status, music_text(url != NULL ? url : asset, a, 480),
	    music_text(error, b, 380), music_text(events, c, 380));

	say(line, (size_t)(k < (int)sizeof(line) ? k : (int)sizeof(line) - 1));
}

static void
item_note(CFNotificationCenterRef center, void *observer, CFNotificationName name, const void *object, CFDictionaryRef info)
{
	char what[200], a[400];

	(void)center;
	(void)observer;
	snprintf(what, sizeof(what), "%s (%s)", music_text((id)name, a, 120), music_text((id)info, a + 200, 190));
	say_item(what, (id)object);
}

static void (*insert_item)(id, SEL, id, id);
static void (*replace_item)(id, SEL, id);
static void (*set_forward_end)(id, SEL, hk_time);
static int items_said;

static void
later_item(id item)
{
	CFRetain((CFTypeRef)item);
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
		say_item("2 s after it was queued", item);
	});
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 8 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
		say_item("8 s after it was queued", item);
		CFRelease((CFTypeRef)item);
	});
}

static void
watched_insert_item(id self, SEL cmd, id item, id after)
{
	if (items_said++ < 20) {
		say_item("queued (AVQueuePlayer insertItem:afterItem:)", item);
		later_item(item);
	}
	insert_item(self, cmd, item, after);
}

static void
watched_replace_item(id self, SEL cmd, id item)
{
	if (item != NULL && items_said++ < 20) {
		say_item("queued (AVPlayer replaceCurrentItemWithItem:)", item);
		later_item(item);
	}
	replace_item(self, cmd, item);
}

static void
watched_set_forward_end(id self, SEL cmd, hk_time end)
{
	char line[200];
	int k = snprintf(line, sizeof(line), "hakios: Music: item %p: forward playback end time %lld/%d (flags %#x)\n", (void *)self,
	    end.value, end.timescale, end.flags);

	say(line, (size_t)k);
	set_forward_end(self, cmd, end);
}

static void
watch_items(void)
{
	static int once;
	static const char *const names[] = { "AVPlayerItemFailedToPlayToEndTimeNotification", "AVPlayerItemDidPlayToEndTimeNotification",
	    "AVPlayerItemNewErrorLogEntryNotification", "AVPlayerItemPlaybackStalledNotification" };

	watch("AVQueuePlayer", "insertItem:afterItem:", (IMP)watched_insert_item, &insert_item);
	watch("AVPlayer", "replaceCurrentItemWithItem:", (IMP)watched_replace_item, &replace_item);
	watch("AVPlayerItem", "setForwardPlaybackEndTime:", (IMP)watched_set_forward_end, &set_forward_end);
	if (once++ == 0) {
		for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
			CFStringRef name = CFStringCreateWithCString(NULL, names[i], kCFStringEncodingUTF8);

			CFNotificationCenterAddObserver(CFNotificationCenterGetLocalCenter(), (const void *)&once, item_note, name, NULL,
			    CFNotificationSuspensionBehaviorDeliverImmediately);
			CFRelease(name);
		}
	}
}


/*
 * mus1o: none of the player-item doors above opened in mus1n (no insertItem:afterItem:, no replaceCurrentItemWithItem:,
 * no AVPlayerItem notification) while the system player said "playing, at 111.0 s" -- so earlier along MediaPlaybackCore's
 * way: MPCModelGenericAVItem's asset loading (loadAssetAndPlayerItem, _isAssetLoadResultValidForPlayback:error:,
 * isAssetURLValid, resolvePlaybackError:withCompletion:) and the AVFoundation objects themselves (an AVURLAsset made,
 * an AVPlayerItem made, a player's rate set).
 */
static void (*load_asset)(id, SEL);
static BOOL (*load_result_valid)(id, SEL, id, id *);
static BOOL (*asset_url_valid)(id, SEL);
static void (*resolve_error)(id, SEL, id, id);
static id (*asset_init)(id, SEL, id, id);
static id (*item_init)(id, SEL, id, id);
static void (*set_rate)(id, SEL, float);
static int engine_said;

static void
engine_line(const char *format, id a, id b)
{
	char line[1500], x[600], y[600];
	int k;

	if (engine_said++ >= 80) return;
	k = snprintf(line, sizeof(line), format, music_text(a, x, 590), music_text(b, y, 590));
	say(line, (size_t)(k < (int)sizeof(line) ? k : (int)sizeof(line) - 1));
}

/* mus1p: the song's file asset as Music's model has it (MPModelFileAsset: loaded or not, and the values) */
static void
say_file_asset(id item)
{
	static const char *const keys[5][2] = {
		{ "MPModelPropertyFileAssetFilePath", "filePath" }, { "MPModelPropertyFileAssetProtectionType", "protectionType" },
		{ "MPModelPropertyFileAssetTraits", "traits" }, { "MPModelPropertyFileAssetNonPurgeable", "isNonPurgeable" },
		{ "MPModelPropertyFileAssetFileSize", "fileSize" },
	};
	id generic = responds(item, "genericObject") ? ((id (*)(id, SEL))objc_msgSend)(item, sel_registerName("genericObject")) : NULL;
	id song = responds(generic, "song") ? ((id (*)(id, SEL))objc_msgSend)(generic, sel_registerName("song")) : NULL;
	id asset = responds(song, "localFileAsset") ? ((id (*)(id, SEL))objc_msgSend)(song, sel_registerName("localFileAsset")) : NULL;
	char line[1400], value[400];
	int k = snprintf(line, sizeof(line), "hakios: Music:   its song's local file asset %s:", asset != NULL ? "" : "NONE");

	for (int i = 0; i < 5 && asset != NULL; i++) {
		id key = (id)CFStringCreateWithCString(NULL, keys[i][0], kCFStringEncodingUTF8);
		int loaded = responds(asset, "hasLoadedValueForKey:") &&
		    ((BOOL (*)(id, SEL, id))objc_msgSend)(asset, sel_registerName("hasLoadedValueForKey:"), key);

		CFRelease((CFTypeRef)key);
		if (!loaded) {
			k += snprintf(line + k, sizeof(line) - (size_t)k, " %s NOT LOADED;", keys[i][1]);
		} else if (i == 0) {
			k += snprintf(line + k, sizeof(line) - (size_t)k, " %s %s;", keys[i][1],
			    music_text(((id (*)(id, SEL))objc_msgSend)(asset, sel_registerName("filePath")), value, 380));
		} else if (i == 3) {
			k += snprintf(line + k, sizeof(line) - (size_t)k, " %s %d;", keys[i][1],
			    (int)((BOOL (*)(id, SEL))objc_msgSend)(asset, sel_registerName(keys[i][1])));
		} else {
			k += snprintf(line + k, sizeof(line) - (size_t)k, " %s %lld;", keys[i][1],
			    (long long)((long (*)(id, SEL))objc_msgSend)(asset, sel_registerName(keys[i][1])));
		}
		if (k >= (int)sizeof(line) - 100) break;
	}
	line[k < (int)sizeof(line) - 1 ? k : (int)sizeof(line) - 2] = 0;
	strlcat(line, "\n", sizeof(line));
	say(line, strlen(line));
}

static id (*evaluate_asset)(id, SEL, id, BOOL, id);

/* MediaPlaybackCore's verdict on the local file (20F66 0x1eba31638): its status, recommendation, types, as it says them */
static id
watched_evaluate_asset(id self, SEL cmd, id properties, BOOL cached, id defaults)
{
	id evaluation = evaluate_asset(self, cmd, properties, cached, defaults);
	id human = responds(evaluation, "humanDescription") ?
	    ((id (*)(id, SEL))objc_msgSend)(evaluation, sel_registerName("humanDescription")) : NULL;

	engine_line("hakios: Music: local file evaluation: %s; %s\n", evaluation, human);
	return evaluation;
}

static void
watched_load_asset(id self, SEL cmd)
{
	engine_line("hakios: Music: MPCModelGenericAVItem loadAssetAndPlayerItem: %s%s\n", self, NULL);
	if (engine_said < 80) say_file_asset(self);
	load_asset(self, cmd);
}

static BOOL
watched_load_result_valid(id self, SEL cmd, id result, id *error)
{
	BOOL valid = load_result_valid(self, cmd, result, error);

	/* the error only when it says no: a caller need not have cleared it */
	engine_line(valid ? "hakios: Music: asset load result VALID: %s%s\n" : "hakios: Music: asset load result NOT valid: %s; "
	    "error %s\n", result, !valid && error != NULL ? *error : NULL);
	return valid;
}

static BOOL
watched_asset_url_valid(id self, SEL cmd)
{
	BOOL valid = asset_url_valid(self, cmd);

	if (!valid) engine_line("hakios: Music: isAssetURLValid: NO for %s%s\n", self, NULL);
	return valid;
}

static void
watched_resolve_error(id self, SEL cmd, id error, id completion)
{
	engine_line("hakios: Music: resolvePlaybackError: %s (item %s)\n", error, self);
	resolve_error(self, cmd, error, completion);
}

static id
watched_asset_init(id self, SEL cmd, id url, id options)
{
	engine_line("hakios: Music: AVURLAsset of %s, options %s\n", url, options);
	return asset_init(self, cmd, url, options);
}

static id
watched_item_init(id self, SEL cmd, id asset, id keys)
{
	id item = item_init(self, cmd, asset, keys);

	engine_line("hakios: Music: AVPlayerItem made of %s (keys %s)\n", asset, keys);
	if (item != NULL && items_said++ < 20) later_item(item);
	return item;
}

static void
watched_set_rate(id self, SEL cmd, float rate)
{
	char line[200];
	int k;

	if (engine_said++ < 80) {
		k = snprintf(line, sizeof(line), "hakios: Music: a player %p: rate %.2f\n", (void *)self, rate);
		say(line, (size_t)k);
	}
	set_rate(self, cmd, rate);
}

static void
watch_engine(void)
{
	watch("MPCModelGenericAVItem", "loadAssetAndPlayerItem", (IMP)watched_load_asset, &load_asset);
	watch("MPCModelGenericAVItem", "_isAssetLoadResultValidForPlayback:error:", (IMP)watched_load_result_valid, &load_result_valid);
	watch("MPCModelGenericAVItem", "isAssetURLValid", (IMP)watched_asset_url_valid, &asset_url_valid);
	watch("MPCModelGenericAVItem", "resolvePlaybackError:withCompletion:", (IMP)watched_resolve_error, &resolve_error);
	watch("AVURLAsset", "initWithURL:options:", (IMP)watched_asset_init, &asset_init);
	watch("AVPlayerItem", "initWithAsset:automaticallyLoadedAssetKeys:", (IMP)watched_item_init, &item_init);
	watch("AVPlayer", "setRate:", (IMP)watched_set_rate, &set_rate);
	watch("MPCAssetLoadPropertiesLocalFileEvaluator", "evaluateAssetLoadProperties:allowingCachedAssets:defaults:",
	    (IMP)watched_evaluate_asset, &evaluate_asset);
}

static void
watch_music(int when)
{
	char line[200];
	int k;

	watch("MPModelLibraryRequest", "newOperationWithResponseHandler:", (IMP)watched_new_operation, &new_operation);
	watch("MPCExplicitContentAuthorizationManager", "isItemAuthorized:shouldAskForAuthorization:", (IMP)watched_authorized,
	    &authorized);
	watch("ML3DatabaseConnection", "_internalExecuteQuery:withParameters:limitProperty:limitValue:", (IMP)watched_internal_query,
	    &internal_query);
	watch("ML3DatabaseConnection", "_prepareStatement:error:", (IMP)watched_prepare_statement, &prepare_statement);
	watch_items();
	watch_engine();
	k = snprintf(line, sizeof(line), "hakios: Music: +%d s: watching its model requests %s, explicit-content checks %s, "
	    "ML3's SQL %s/%s, player items %s, engine %s/%s/%s (mus1o)\n", when, new_operation != NULL ? "yes" : "NO (no class yet)",
	    authorized != NULL ? "yes" : "NO (no class yet)", internal_query != NULL ? "yes" : "NO",
	    prepare_statement != NULL ? "yes" : "NO", insert_item != NULL ? "yes" : "NO", load_asset != NULL ? "yes" : "NO",
	    asset_init != NULL ? "yes" : "NO", item_init != NULL ? "yes" : "NO");
	say(line, (size_t)k);
}

static id (*orig_brawl_eagl_api)(id, SEL, unsigned long);
static id (*orig_brawl_eagl_share)(id, SEL, unsigned long, id);

static id
brawl_eagl_init_api(id self, SEL cmd, unsigned long api)
{
	id ctx = orig_brawl_eagl_api ? orig_brawl_eagl_api(self, cmd, api) : NULL;
	sayf("hakios: Brawl Stars: EAGLContext initWithAPI:%lu -> %s\n", api, ctx != NULL ? "context" : "nil");
	return ctx;
}

static id
brawl_eagl_init_share(id self, SEL cmd, unsigned long api, id sg)
{
	id ctx = orig_brawl_eagl_share ? orig_brawl_eagl_share(self, cmd, api, sg) : NULL;
	sayf("hakios: Brawl Stars: EAGLContext initWithAPI:%lu sharegroup -> %s\n", api, ctx != NULL ? "context" : "nil");
	return ctx;
}

static void
brawl_gles_guard(void)
{
	void *metal = dlopen("/System/Library/Frameworks/Metal.framework/Metal", RTLD_NOW);
	id (*make_device)(void) = metal != NULL ? (id (*)(void))dlsym(metal, "MTLCreateSystemDefaultDevice") : NULL;
	Class player = objc_getClass("GKLocalPlayer");
	Class queue = objc_getClass("SKPaymentQueue");

	if (make_device != NULL) {
		id dev = make_device();
		const char *dname = "nil";
		if (dev != NULL) {
			id ns = ((id (*)(id, SEL))objc_msgSend)(dev, sel_registerName("name"));
			if (ns != NULL) {
				dname = ((const char *(*)(id, SEL))objc_msgSend)(ns, sel_registerName("UTF8String"));
			}
		}
		sayf("hakios: Brawl Stars: MTLCreateSystemDefaultDevice -> %s\n", dname ? dname : "(unnamed)");
	}
	sayf("hakios: Brawl Stars: GameKit %s, StoreKit %s\n",
	    player != NULL ? "linked" : "absent", queue != NULL ? "linked" : "absent");
	watch("EAGLContext", "initWithAPI:", (IMP)brawl_eagl_init_api, &orig_brawl_eagl_api);
	watch("EAGLContext", "initWithAPI:sharegroup:", (IMP)brawl_eagl_init_share, &orig_brawl_eagl_share);
}

__attribute__((constructor))
static void
hakios_app_init(void)
{
	static const int signals[] = { SIGTRAP, SIGABRT, SIGILL, SIGSEGV, SIGBUS, SIGSYS };
	struct sigaction action = { 0 };
	const char *name = getprogname();
	char line[200];
	size_t length = 0;
	int n;

	if (name == NULL) {
		return;
	}
	who = name;
	slide = (uintptr_t)_dyld_get_shared_cache_range(&length) - CACHE_BASE;
	t120_setup();
	/*
	 * An application's standard error goes nowhere here, and that is where the Swift runtime says
	 * what it is about to die of ("Fatal error: ..."), so it is pointed at the console.
	 */
	console = open("/dev/console", O_WRONLY);
	if (console >= 0) {
		dup2(console, 2);
	}
	action.sa_sigaction = killed;
	action.sa_flags = SA_SIGINFO | SA_NODEFER | SA_RESETHAND;
	sigemptyset(&action.sa_mask);
	for (unsigned i = 0; i < sizeof(signals) / sizeof(signals[0]); i++) {
		sigaction(signals[i], &action, NULL);
	}
	if (strcmp(name, "Sileo") == 0) {
		dispatch_async(dispatch_get_main_queue(), ^{ keep_to_the_repositories(); });
	}
	if (strcmp(name, "Brawl Stars") == 0 || strcmp(name, "BrawlStars") == 0) {
		dispatch_async(dispatch_get_main_queue(), ^{ brawl_gles_guard(); });
	}
	if (strcmp(name, "Camera") == 0) { /* f46_09_camera_init_eperm */
		char ba[8192];
		size_t bsz = sizeof(ba) - 1;
		struct vayu_cam_05x_f41_cfg f41c;
		struct vayu_cam_05x_f42_cfg f42c;
		struct vayu_cam_f43_cfg f43c;
		struct vayu_cam_05x_f46_cfg f46c;
		memset(ba, 0, sizeof(ba));
		memset(&f41c, 0, sizeof(f41c));
		memset(&f42c, 0, sizeof(f42c));
		memset(&f43c, 0, sizeof(f43c));
		memset(&f46c, 0, sizeof(f46c));
		errno = 0;
		int sysctl_rc = sysctlbyname("kern.bootargs", ba, &bsz, NULL, 0);
		int sysctl_err = errno;
		uint8_t *pbuf = NULL;
		size_t plen = 0u;
		bool sysctl_eperm = (sysctl_rc != 0 || ba[0] == '\0');
		if (!sysctl_eperm) {
			ba[bsz < sizeof(ba) ? bsz : sizeof(ba) - 1] = '\0';
			vayu_cam_05x_f41_cfg_parse(ba, &f41c);
			vayu_cam_05x_f42_cfg_parse(ba, &f42c);
			vayu_cam_f43_cfg_parse(ba, &f43c);
		} else {
			int pfd = open(VAYU_F46_CMCAPTURE_D22_PLIST, O_RDONLY);
			if (pfd >= 0) {
				pbuf = (uint8_t *)malloc(131072u);
				if (pbuf != NULL) {
					ssize_t nr;
					while (plen < 131072u && (nr = read(pfd, pbuf + plen, 131072u - plen)) > 0) {
						plen += (size_t)nr;
					}
				}
				close(pfd);
			}
		}
		vayu_cam_05x_f46_cfg_resolve(sysctl_eperm ? NULL : ba, sysctl_eperm, pbuf, plen, &f46c);
		if (pbuf != NULL) free(pbuf);
		if (f46c.from_eperm_plist) {
			f41c.cam_05x = true;
			f41c.ui_platter_hook = true;
			f42c.umbrella_f42 = true;
			f42c.avgq_hook = true;
			f42c.avdev_hook = true;
			f42c.zoom_ctrl_hook = true;
			f43c.zoom_ctrl_hook = true;
			f43c.cam_flash = (access("/dev/hakios-torch", F_OK) == 0);
		}
		vayu_f46_enabled = f46c.enabled;
		vayu_f43_f42_enabled = f42c.umbrella_f42 || f46c.enabled;
		vayu_f43_zoomctl_gate = (f43c.zoom_ctrl_hook || f42c.umbrella_f42 || f46c.enabled);
		vayu_f43_avgq_05x_enabled = (f42c.avgq_hook || f46c.enabled) && vayu_f43_should_install_05x_hooks(f41c.ui_platter_hook, f42c.umbrella_f42 || f46c.enabled, f41c.cam_05x);
		vayu_f43_cam_flash_enabled = f43c.cam_flash;
		vayu_f42_logf("vayu_cam_05x_f46: Camera init enabled=%d eperm_plist=%d sysctl_rc=%d errno=%d plist_len=%zu\n",
		    f46c.enabled ? 1 : 0, f46c.from_eperm_plist ? 1 : 0, sysctl_rc, sysctl_err, plen);
		if (vayu_f43_should_install_05x_hooks(f41c.ui_platter_hook, f42c.umbrella_f42, f41c.cam_05x)) { /* f41_02_cam_platter_hook */
			if (f42c.avgq_hook || f43c.cam_flash) {
				vayu_f42_install_avgestalt_hooks();
			}
			(void)dlopen("/System/Library/PrivateFrameworks/CameraUI.framework/CameraUI", RTLD_LAZY | RTLD_GLOBAL);
			Class cc = objc_getClass("CAMCaptureCapabilities");
			if (cc != Nil) {
				unsigned hooked = vayu_f41_install_cam_05x_hooks(cc);
				char fb[224];
				int fn = snprintf(fb, sizeof(fb), "vayu_cam_05x_f43: hooked %u CAMCaptureCapabilities methods + initWithHostProcess: ivars (platter=%d f42=%d avgq=%d flash=%d)\n",
				    hooked, f41c.ui_platter_hook ? 1 : 0, f42c.umbrella_f42 ? 1 : 0, f42c.avgq_hook ? 1 : 0, f43c.cam_flash ? 1 : 0);
				if (fn > 0) say(fb, (size_t)fn);
			}
			if (f42c.avdev_hook) {
				vayu_f42_install_avdev_hooks();
			}
			if (f42c.zoom_ctrl_hook || f43c.zoom_ctrl_hook) {
				vayu_f42_install_zoom_ctrl_hooks();
			}
			if (f43c.cam_flash) {
				vayu_f43_install_flash_hooks();
			}
		} else if (f43c.cam_flash) {
			vayu_f42_install_avgestalt_hooks();
			vayu_f43_install_flash_hooks();
		}
		if (!vayu_f43_should_install_05x_hooks(f41c.ui_platter_hook, f42c.umbrella_f42, f41c.cam_05x) && f41c.cam_05x) {
			{
				(void)dlopen("/System/Library/PrivateFrameworks/CameraUI.framework/CameraUI", RTLD_LAZY | RTLD_GLOBAL);
				Class cc = objc_getClass("CAMCaptureCapabilities");
				if (cc != Nil) {
					BOOL (^yesBlk)(id) = ^BOOL(id _s) { (void)_s; return YES; };
					BOOL (^noBlk)(id) = ^BOOL(id _s) { (void)_s; return NO; };
					BOOL (^backPosBlk)(id, long) = ^BOOL(id _s, long pos) { (void)_s; return pos == 0; };
					BOOL (^wideDualModeBlk)(id, long, long, long) = ^BOOL(id _s, long mode, long pos, long vcfg) {
						(void)_s; (void)vcfg;
						return pos == 0 && (mode == 0 || mode == 1 || mode == 4 || mode == 5);
					};
					double (^sw2dBlk)(id) = ^double(id _s) { (void)_s; return 2.0; };
					float (^sw2fBlk)(id) = ^float(id _s) { (void)_s; return 2.0f; };
					double (^swPos2dBlk)(id, long) = ^double(id _s, long pos) { (void)_s; return pos == 0 ? 2.0 : 1.0; };
					float (^swPos2fBlk)(id, long) = ^float(id _s, long pos) { (void)_s; return pos == 0 ? 2.0f : 1.0f; };

					IMP impYes = imp_implementationWithBlock((id)yesBlk);
					IMP impNo = imp_implementationWithBlock((id)noBlk);
					IMP impBackPos = imp_implementationWithBlock((id)backPosBlk);
					IMP impWDMode = imp_implementationWithBlock((id)wideDualModeBlk);
					IMP impSw2d = imp_implementationWithBlock((id)sw2dBlk);
					IMP impSw2f = imp_implementationWithBlock((id)sw2fBlk);
					IMP impSwPos2d = imp_implementationWithBlock((id)swPos2dBlk);
					IMP impSwPos2f = imp_implementationWithBlock((id)swPos2fBlk);

					const char *yes_sels[] = {
						"isBackSuperWideSupported", "backSuperWideSupported", "isSuperWideSupported",
						"isBackWideDualSupported", "backWideDualSupported", "isWideDualSupported", "wideDualSupported",
						NULL
					};
					const char *no_sels[] = {
						"isBackDualSupported", "isBackTelephotoSupported", "isBackTripleCameraSupported",
						"isDualSupported", "isDualSupportedForDevicePosition:",
						"isDualSupportedForMode:devicePosition:videoConfiguration:",
						"isTelephotoSupported", "isTelephotoSupportedForDevicePosition:",
						"isTripleCameraSupported", "isTripleCameraSupportedForDevicePosition:",
						NULL
					};
					const char *pos_sels[] = {
						"isSuperWideSupportedForDevicePosition:",
						"isWideDualSupportedForDevicePosition:",
						NULL
					};
					unsigned hooked = 0;
					for (int i = 0; yes_sels[i] != NULL; i++) {
						Method m = class_getInstanceMethod(cc, sel_registerName(yes_sels[i]));
						if (m != NULL) {
							const char *enc = method_getTypeEncoding(m);
							if (enc && (enc[0] == 'B' || enc[0] == 'c')) {
								method_setImplementation(m, impYes);
								hooked++;
								char mb[180];
								int mn = snprintf(mb, sizeof(mb), "vayu_cam_05x_hook: -%s (%s) -> YES\n", yes_sels[i], enc);
								if (mn > 0) say(mb, (size_t)mn);
							}
						}
					}
					for (int i = 0; no_sels[i] != NULL; i++) {
						Method m = class_getInstanceMethod(cc, sel_registerName(no_sels[i]));
						if (m != NULL) {
							const char *enc = method_getTypeEncoding(m);
							if (enc && (enc[0] == 'B' || enc[0] == 'c')) {
								method_setImplementation(m, impNo);
								hooked++;
								char mb[180];
								int mn = snprintf(mb, sizeof(mb), "vayu_cam_05x_hook: -%s (%s) -> NO\n", no_sels[i], enc);
								if (mn > 0) say(mb, (size_t)mn);
							}
						}
					}
					for (int i = 0; pos_sels[i] != NULL; i++) {
						Method m = class_getInstanceMethod(cc, sel_registerName(pos_sels[i]));
						if (m != NULL) {
							const char *enc = method_getTypeEncoding(m);
							if (enc && (enc[0] == 'B' || enc[0] == 'c')) {
								method_setImplementation(m, impBackPos);
								hooked++;
								char mb[180];
								int mn = snprintf(mb, sizeof(mb), "vayu_cam_05x_hook: -%s (%s) -> (pos==0)\n", pos_sels[i], enc);
								if (mn > 0) say(mb, (size_t)mn);
							}
						}
					}
					{
						Method m = class_getInstanceMethod(cc, sel_registerName("isWideDualSupportedForMode:devicePosition:videoConfiguration:"));
						if (m != NULL) {
							const char *enc = method_getTypeEncoding(m);
							if (enc && (enc[0] == 'B' || enc[0] == 'c')) {
								method_setImplementation(m, impWDMode);
								hooked++;
								char mb[180];
								int mn = snprintf(mb, sizeof(mb), "vayu_cam_05x_hook: -isWideDualSupportedForMode:... (%s) -> pos==0\n", enc);
								if (mn > 0) say(mb, (size_t)mn);
							}
						}
					}
					{
						Method m = class_getInstanceMethod(cc, sel_registerName("wideDualCameraSwitchOverZoomFactorForDevicePosition:"));
						if (m != NULL) {
							const char *enc = method_getTypeEncoding(m);
							if (enc && (enc[0] == 'd' || enc[0] == 'f')) {
								method_setImplementation(m, enc[0] == 'd' ? impSwPos2d : impSwPos2f);
								hooked++;
								char mb[180];
								int mn = snprintf(mb, sizeof(mb), "vayu_cam_05x_hook: -wideDualCameraSwitchOverZoomFactorForDevicePosition: (%s) -> 2.0\n", enc);
								if (mn > 0) say(mb, (size_t)mn);
							}
						}
					}
					{
						Method m = class_getInstanceMethod(cc, sel_registerName("_backWideDualCameraSwitchOverZoomFactor"));
						if (m != NULL) {
							const char *enc = method_getTypeEncoding(m);
							if (enc && (enc[0] == 'd' || enc[0] == 'f')) {
								method_setImplementation(m, enc[0] == 'd' ? impSw2d : impSw2f);
								hooked++;
								char mb[180];
								int mn = snprintf(mb, sizeof(mb), "vayu_cam_05x_hook: -_backWideDualCameraSwitchOverZoomFactor (%s) -> 2.0\n", enc);
								if (mn > 0) say(mb, (size_t)mn);
							}
						}
					}
					char fb[128];
					int fn = snprintf(fb, sizeof(fb), "vayu_cam_05x_hook: f23 hooked %u CAMCaptureCapabilities methods\n", hooked);
					if (fn > 0) say(fb, (size_t)fn);
				}
			}
		}
	}
	if (strcmp(name, "Music") == 0) {
		/* MediaPlayer and MediaPlaybackCore are loaded with the application, after this constructor: a moment later */
		dispatch_async(dispatch_get_main_queue(), ^{ watch_music(0); });
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{ watch_music(3); });
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 8 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{ own_request(8); });
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 45 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{ own_request(45); });
	}
	watch("UIApplication", "beginBackgroundTaskWithExpirationHandler:", (IMP)watched_begin_task, &begin_task);
	/*
	 * NSURLSessionTask alone: its subclasses inherit the very same method, and watching it twice
	 * would leave ours as the "original" of itself -- a call that never returns.
	 */
	watch("NSURLSessionTask", "resume", (IMP)watched_resume_task, &resume_task);
	watch("NSFileManager", "moveItemAtURL:toURL:error:", (IMP)watched_move_url, &move_url);
	watch("NSFileManager", "copyItemAtURL:toURL:error:", (IMP)watched_copy_url, &copy_url);
	watch("NSFileManager", "moveItemAtPath:toPath:error:", (IMP)watched_move_path, &move_path);
	watch("NSFileManager", "copyItemAtPath:toPath:error:", (IMP)watched_copy_path, &copy_path);
	n = snprintf(line, sizeof(line), "hakios: %s: started as uid %d (effective %d), watching for what kills it\n",
	    name, (int)getuid(), (int)geteuid());
	say(line, (size_t)(n > 0 ? n : 0));
}
