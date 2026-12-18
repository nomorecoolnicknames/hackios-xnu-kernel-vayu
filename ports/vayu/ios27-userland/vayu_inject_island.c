/*
 * libhakios-vayu-island.dylib: the Dynamic Island, in SpringBoard, round this phone's own camera hole.
 *
 * Where the island comes from. SpringBoard shows it (its "system aperture") where SpringBoardServices'
 * SBSIsSystemApertureAvailable() says so, and that asks one thing of MobileGestalt:
 * MGGetBoolAnswer("DeviceSupportsDynamicIsland") (24B119: the block of SBSIsSystemApertureAvailable;
 * TelephonyUtilities, QuartzCore and others ask the same key). The iPhone whose identity this phone
 * has (the device tree's /product, arch/arm64/boot/mkidentity.py) has no island, so the answer is no.
 * Answered yes here, SpringBoard makes the island; it is then drawn black where gain maps are not
 * (draw_black()) and placed round the punch hole this phone's camera has at the top of its screen
 * (place()). The screen's size and class stay as they are: the identity of an iPhone with an island
 * would draw some twice the pixels.
 *
 * Why a patch. The callers are in the dyld shared cache, bound to libMobileGestalt directly, where
 * __interpose does not reach (a first try with it was never called: run 105706). So MGGetBoolAnswer
 * and MGCopyAnswer themselves are made to branch here -- ldr x16, #8; br x16; the address, over the
 * first 16 bytes of the function, which vayu_mg27_prologue.h decodes first (it refuses anything that
 * is not a prologue a compiler makes, and keeps the words it replaces) -- and every other key is
 * answered by MGCopyAnswerWithError(key, NULL, NULL), which does what MGCopyAnswer does (24B119: both
 * are the lookup of the key in the global cache, the error left out), MGGetBoolAnswer's answer being
 * whether that is kCFBooleanTrue, as its own code has it. The page is turned writable with
 * VM_PROT_COPY -- a private copy for this process -- with SpringBoard's other threads stopped across
 * the write, then executable again and the instruction cache invalidated. Anything that does not add
 * up (no such symbol, a prologue the decoder does not know, a page that will not turn) and both
 * functions are left exactly as they were, the first one put back if the second failed.
 *
 * Where it is drawn. This phone's camera is a round hole: 1080 x 2400 pixels, its centre 540, 52 --
 * some 46 pixels across, at the top of the screen. The island's idle pill is given in those pixels:
 * vayu_island_px=TOP,WIDTH,HEIGHT, default 8,230,88 -- a pill whose middle is 52 pixels down, round
 * the hole and no further. They are turned into the points SpringBoard lays out in by the screen the
 * iPhone identity has (414 x 896 points over 1080 x 2400 pixels), which is what
 * SBUISystemApertureLayoutMetrics' sensorRegionSize (the pill, and what the compact and minimal sizes
 * are made from) and _minimumScreenEdgeInset (its distance from the top) are replaced to say.
 *
 * vayu_island=1 turns all of it on (default 0: MobileGestalt and SpringBoard as they are);
 * vayu_island_px= moves it; vayu_island_dump=1 prints what SpringBoard made of it, a minute and three
 * minutes after its start.
 *
 * The file is a straight port of oosex_inject_island.c (the same island on the same phone), with this
 * phone's geometry as the default and the prologue patch of f31 (vayu_mg27_prologue.h) in place of
 * the unchecked 16 bytes it wrote.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CGGeometry.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <libkern/OSCacheControl.h>
#include <mach/mach.h>
#include <mach/thread_act.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <ptrauth.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

#include "vayu_mg27_prologue.h"

#ifndef NSEC_PER_SEC
#define NSEC_PER_SEC   1000000000ull   /* (the SDK's, where a compile does not bring it in) */
#endif

extern CFTypeRef MGCopyAnswerWithError(CFStringRef key, void *unused, int *error) __attribute__((weak_import));

static void
say(const char *text)
{
	write(2, text, strlen(text));
}

static bool
is_island(CFStringRef key)
{
	return key != NULL && CFGetTypeID(key) == CFStringGetTypeID() &&
	       CFStringCompare(key, CFSTR("DeviceSupportsDynamicIsland"), 0) == kCFCompareEqualTo;
}

static bool told;

static void
tell(const char *how)
{
	if (!told) {
		char line[128];

		told = true;
		snprintf(line, sizeof(line), "hakios: island: %s(DeviceSupportsDynamicIsland) -> yes\n", how);
		say(line);
	}
}

static bool
our_MGGetBoolAnswer(CFStringRef key)
{
	CFTypeRef answer;
	bool yes;

	if (is_island(key)) {
		tell("MGGetBoolAnswer");
		return true;
	}
	answer = MGCopyAnswerWithError != NULL ? MGCopyAnswerWithError(key, NULL, NULL) : NULL;
	yes = answer != NULL && answer == kCFBooleanTrue;
	if (answer != NULL) {
		CFRelease(answer);
	}
	return yes;
}

static CFTypeRef
our_MGCopyAnswer(CFStringRef key)
{
	if (is_island(key)) {
		tell("MGCopyAnswer");
		return kCFBooleanTrue;   /* (a constant: the caller's CFRelease of it does nothing) */
	}
	return MGCopyAnswerWithError != NULL ? MGCopyAnswerWithError(key, NULL, NULL) : NULL;
}

/*
 * The other threads, stopped for a write of instructions (16 bytes are not written atomically, and a
 * thread in the middle of them would run half a prologue) and started again: only the ones this
 * stopped are resumed, and no lock a stopped thread could hold is taken between the two calls.
 */
#define ISLAND_THREADS_MAX      4096

struct island_threads {
	thread_act_array_t      list;
	mach_msg_type_number_t  count;
	mach_port_t             self;
};

static char island_mine[ISLAND_THREADS_MAX];

static void
threads_stop(struct island_threads *t)
{
	mach_msg_type_number_t n;

	t->list = NULL;
	t->count = 0;
	t->self = MACH_PORT_NULL;
	if (task_threads(mach_task_self(), &t->list, &t->count) != KERN_SUCCESS || t->list == NULL) {
		t->count = 0;
		return;
	}
	t->self = mach_thread_self();
	n = t->count < ISLAND_THREADS_MAX ? t->count : ISLAND_THREADS_MAX;
	for (mach_msg_type_number_t i = 0; i < n; i++) {
		island_mine[i] = 0;
	}
	if (t->count > ISLAND_THREADS_MAX) {
		return;                 /* (too many to stop: patched with them running, as oosex does) */
	}
	for (mach_msg_type_number_t i = 0; i < t->count; i++) {
		if (t->list[i] != t->self && thread_suspend(t->list[i]) == KERN_SUCCESS) {
			island_mine[i] = 1;
		}
	}
}

static void
threads_go(struct island_threads *t)
{
	if (t->list != NULL) {
		for (mach_msg_type_number_t i = 0; i < t->count; i++) {
			if (i < ISLAND_THREADS_MAX && island_mine[i]) {
				thread_resume(t->list[i]);
			}
			mach_port_deallocate(mach_task_self(), t->list[i]);
		}
		vm_deallocate(mach_task_self(), (vm_address_t)t->list, t->count * sizeof(thread_t));
		t->list = NULL;
	}
	if (t->self != MACH_PORT_NULL) {
		mach_port_deallocate(mach_task_self(), t->self);
		t->self = MACH_PORT_NULL;
	}
}

/* the 16 bytes at WHERE made what WORDS say (SAVED: back, if the page will not be code again) */
static bool
write_code(uintptr_t where, const uint32_t words[VMG_PATCH_WORDS], const uint32_t saved[VMG_PATCH_WORDS])
{
	vm_address_t page = (vm_address_t)(where & ~(uintptr_t)(vm_page_size - 1));
	vm_size_t len = (vm_size_t)(((where + VMG_PATCH_BYTES + (uintptr_t)vm_page_size - 1) &
	    ~(uintptr_t)(vm_page_size - 1)) - page);
	struct island_threads threads;
	kern_return_t kr;

	threads_stop(&threads);
	kr = vm_protect(mach_task_self(), page, len, 0, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY);
	if (kr != KERN_SUCCESS) {
		threads_go(&threads);
		say("hakios: island: the page will not turn writable: left alone\n");
		return false;
	}
	memcpy((void *)where, words, VMG_PATCH_BYTES);
	kr = vm_protect(mach_task_self(), page, len, 0, VM_PROT_READ | VM_PROT_EXECUTE);
	if (kr != KERN_SUCCESS) {
		memcpy((void *)where, saved, VMG_PATCH_BYTES);
		(void)vm_protect(mach_task_self(), page, len, 0, VM_PROT_READ | VM_PROT_EXECUTE);
		sys_icache_invalidate((void *)where, VMG_PATCH_BYTES);
		threads_go(&threads);
		say("hakios: island: the page will not turn executable again: left alone\n");
		return false;
	}
	sys_icache_invalidate((void *)where, VMG_PATCH_BYTES);
	threads_go(&threads);
	return true;
}

/*
 * The function at NAME made to branch to TO -- decoded first, and only if it is a prologue the
 * decoder knows (the four words are kept in PRO, which unbranch() puts back, and the address in
 * WHERE).
 */
static bool
branch(const char *name, const void *to, struct vmg_prologue *pro, uintptr_t *where_out)
{
	void *at = dlsym(RTLD_DEFAULT, name);
	const char *why = NULL;
	uint32_t words[VMG_PATCH_WORDS];
	uintptr_t where, target = (uintptr_t)ptrauth_strip(to, ptrauth_key_function_pointer);
	char line[192];

	if (at == NULL) {
		snprintf(line, sizeof(line), "hakios: island: no %s: left alone\n", name);
		say(line);
		return false;
	}
	where = (uintptr_t)ptrauth_strip(at, ptrauth_key_function_pointer);
	*where_out = where;
	if (!vmg_decode((const uint32_t *)where, pro, &why)) {
		snprintf(line, sizeof(line), "hakios: island: %s not patched: %s\n", name, why != NULL ? why : "?");
		say(line);
		return false;
	}
	vmg_encode_branch((uint64_t)target, words);
	if (!write_code(where, words, pro->saved)) {
		return false;
	}
	snprintf(line, sizeof(line), "hakios: island: %s branched to ours over %s%s\n", name,
	    vmg_kind_name(pro->kind), pro->pac ? " (arm64e, PAC stripped)" : "");
	say(line);
	return true;
}

/* the words PRO saved, back where they were (the first patch, when the second one did not take) */
static void
unbranch(const char *name, const struct vmg_prologue *pro, uintptr_t where)
{
	if (write_code(where, pro->saved, pro->saved)) {
		char line[128];

		snprintf(line, sizeof(line), "hakios: island: %s put back: MobileGestalt as it was\n", name);
		say(line);
	}
}

/*
 * What SpringBoard draws the island with. Its black is a CAGainMapLayer (_SBGainMapView: in the
 * island's shapes, the idle pill of _SBSystemApertureMagiciansCurtainView and the container's
 * background), which an iPhone's display pipe turns into dark pixels by itself and this phone's
 * render server leaves out: the island was there, frame and all (island_dump=1: a 94.67 x 36.67 point
 * pill at 159.5, 11.33, run 112111), and nothing was seen of it. Beside each gain map SpringBoard
 * keeps a black view of the same shape for where gain maps are not shown (SBGainMapSubstituteView,
 * hidden, its layer kept off the main display by disableUpdateMask 3 until the island is cloned to
 * another display). Here that view is never hidden and its layer never kept off a display: the island
 * is drawn black in the ordinary way.
 */
static IMP super_set_hidden;
static Class substitute_layer;

static void
substitute_set_hidden(id self, SEL _cmd, BOOL hidden)
{
	(void)hidden;
	((void (*)(id, SEL, BOOL))super_set_hidden)(self, _cmd, NO);
}

static Class
substitute_layer_class(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return substitute_layer;
}

static IMP super_disable_update_mask;

static void
substitute_layer_disable_update_mask(id self, SEL _cmd, unsigned long long mask)
{
	(void)mask;
	((void (*)(id, SEL, unsigned long long))super_disable_update_mask)(self, _cmd, 0);
}

/* a method's type encoding without the offsets ("v20@0:8B16" -> "v@:B") */
static void
types_of(Method m, char *out, size_t size)
{
	const char *t = m != NULL ? method_getTypeEncoding(m) : NULL;
	size_t n = 0;

	for (; t != NULL && *t != '\0' && n + 1 < size; t++) {
		if (*t < '0' || *t > '9') {
			out[n++] = *t;
		}
	}
	out[n] = '\0';
}

static bool
typed(Method m, const char *want)
{
	char types[64];

	types_of(m, types, sizeof(types));
	return strcmp(types, want) == 0;
}

/* a method of one integer argument and no result: "v@:" and one of I, i, Q, q (a mask's width is not assumed) */
static bool
typed_mask(Method m)
{
	return typed(m, "v@:I") || typed(m, "v@:i") || typed(m, "v@:Q") || typed(m, "v@:q");
}

static void
draw_black(void)
{
	Class view = objc_getClass("SBGainMapSubstituteView"), layer = objc_getClass("CALayer");
	SEL hidden = sel_registerName("setHidden:"), layer_class = sel_registerName("layerClass");
	SEL mask = sel_registerName("setDisableUpdateMask:");
	Method super_hidden = view != Nil ? class_getInstanceMethod(class_getSuperclass(view), hidden) : NULL;
	Method super_mask = layer != Nil ? class_getInstanceMethod(layer, mask) : NULL;

	if (view == Nil || layer == Nil || !typed(super_hidden, "v@:B") || !typed_mask(super_mask) ||
	    class_getInstanceMethod(view, hidden) != super_hidden) {
		say("hakios: island: SBGainMapSubstituteView or CALayer not as on 27.2: the island left to its gain maps\n");
		return;
	}
	substitute_layer = objc_allocateClassPair(layer, "HakiosIslandSubstituteLayer", 0);
	if (substitute_layer == Nil) {
		return;
	}
	super_disable_update_mask = method_getImplementation(super_mask);
	class_addMethod(substitute_layer, mask, (IMP)substitute_layer_disable_update_mask, method_getTypeEncoding(super_mask));
	objc_registerClassPair(substitute_layer);
	super_set_hidden = method_getImplementation(super_hidden);
	class_addMethod(view, hidden, (IMP)substitute_set_hidden, method_getTypeEncoding(super_hidden));
	class_addMethod(object_getClass((id)view), layer_class, (IMP)substitute_layer_class, "#16@0:8");
	say("hakios: island: drawn black by SpringBoard's substitute views, not by gain maps\n");
}

/*
 * Where and how large: SpringBoardUIServices' -[SBUISystemApertureLayoutMetrics sensorRegionSize]
 * (the idle pill, and what the compact and minimal sizes are made from) and
 * -[... _minimumScreenEdgeInset] (its distance from the top), both by the artwork subtype: an unknown
 * one -- this phone's identity, 1792 -- gets 94.67 x 36.67 points 11.33 below the top, an iPhone 14
 * Pro's island on a screen of 414 x 896 points. This phone's camera is a round hole much nearer the
 * top. The pill is given in the panel's pixels (1080 x 2400, onto which the 414 x 896 points are
 * stretched): vayu_island_px=TOP,WIDTH,HEIGHT, default 8,230,88 -- round a hole whose centre is some
 * 52 pixels down (the hole is 46 pixels across, so the pill's middle is exactly on it).
 */
static double island_top = 8, island_width = 230, island_height = 88;
static double points_x = 414.0 / 1080.0, points_y = 896.0 / 2400.0;

static CGSize
our_sensor_region_size(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return CGSizeMake(island_width * points_x, island_height * points_y);
}

static double
our_minimum_screen_edge_inset(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return island_top * points_y;
}

static void
place(const char *args)
{
	Class metrics = objc_getClass("SBUISystemApertureLayoutMetrics");
	Method size = metrics != Nil ? class_getInstanceMethod(metrics, sel_registerName("sensorRegionSize")) : NULL;
	Method inset = metrics != Nil ? class_getInstanceMethod(metrics, sel_registerName("_minimumScreenEdgeInset")) : NULL;
	const char *at = strstr(args, "vayu_island_px=");
	char line[160];

	if (at != NULL) {
		int top, width, height;

		if (sscanf(at + strlen("vayu_island_px="), "%d,%d,%d", &top, &width, &height) == 3 && top >= 0 &&
		    width > 0 && height > 0) {
			island_top = top;
			island_width = width;
			island_height = height;
		}
	}
	if (!typed(size, "{CGSize=dd}@:") || !typed(inset, "d@:")) {
		say("hakios: island: SBUISystemApertureLayoutMetrics not as on 27.2: the island where SpringBoard puts it\n");
		return;
	}
	method_setImplementation(size, (IMP)our_sensor_region_size);
	method_setImplementation(inset, (IMP)our_minimum_screen_edge_inset);
	snprintf(line, sizeof(line), "hakios: island: %.0f x %.0f pixels, %.0f below the top (%.2f x %.2f points, %.2f)\n",
	         island_width, island_height, island_top, island_width * points_x, island_height * points_y,
	         island_top * points_y);
	say(line);
}

/*
 * vayu_island_dump=1: what SpringBoard made of it, a minute and three minutes after its start -- the
 * aperture said available, the artwork subtype, SpringBoardUIServices' metrics of the sensor region,
 * and every window, those of the aperture with their views.
 */
static SEL
sel(const char *name)
{
	return sel_registerName(name);
}

static bool
has(id o, const char *name)
{
	return o != nil && class_respondsToSelector(object_getClass(o), sel(name));
}

static id
call(id o, const char *name)
{
	return has(o, name) ? ((id (*)(id, SEL))objc_msgSend)(o, sel(name)) : nil;
}

static const char *
text_of(id s)
{
	const char *t = s != nil ? ((const char *(*)(id, SEL))objc_msgSend)(s, sel("UTF8String")) : NULL;

	return t != NULL ? t : "(nil)";
}

static void
sayf_lines(const char *head, const char *text, size_t most)
{
	char line[400];
	size_t n = 0;

	while (*text != '\0' && n < most) {
		const char *end = strchr(text, '\n');
		size_t len = end != NULL ? (size_t)(end - text) : strlen(text);

		snprintf(line, sizeof(line), "hakios: island: %s %.*s\n", head, (int)(len > 300 ? 300 : len), text);
		say(line);
		n += len + 1;
		text += len;
		if (*text == '\n') {
			text++;
		}
	}
}

static void
dump(void)
{
	bool (*available)(void) = (bool (*)(void))dlsym(RTLD_DEFAULT, "SBSIsSystemApertureAvailable");
	long long (*subtype)(void) = (long long (*)(void))dlsym(RTLD_DEFAULT, "SBFEffectiveArtworkSubtype");
	Class metrics_class = objc_getClass("SBUISystemApertureLayoutMetrics"), window_class = objc_getClass("UIWindow");
	id m = metrics_class != nil ? call((id)metrics_class, "sharedInstanceForEmbeddedDisplay") : nil, all;
	char line[400];
	long count;

	snprintf(line, sizeof(line), "hakios: island: dump: available %d subtype %lld metrics %s\n",
	         available != NULL ? available() : -1, subtype != NULL ? subtype() : -1LL, m != nil ? "yes" : "no");
	say(line);
	if (m != nil) {
		CGSize s = ((CGSize (*)(id, SEL))objc_msgSend)(m, sel("sensorRegionSize"));
		CGRect r = ((CGRect (*)(id, SEL))objc_msgSend)(m, sel("interSensorRegionInWindowSpace"));
		CGSize c = ((CGSize (*)(id, SEL))objc_msgSend)(m, sel("maximumCompactSize"));
		CGSize mn = ((CGSize (*)(id, SEL))objc_msgSend)(m, sel("minimumMinimalSize"));
		long long v = ((long long (*)(id, SEL))objc_msgSend)(m, sel("sensorVariant"));

		snprintf(line, sizeof(line), "hakios: island: dump: sensor %.2fx%.2f intersensor %.2f,%.2f %.2fx%.2f variant %lld "
		         "compact %.2fx%.2f minimal %.2fx%.2f\n", s.width, s.height, r.origin.x, r.origin.y, r.size.width,
		         r.size.height, v, c.width, c.height, mn.width, mn.height);
		say(line);
	}
	if (window_class == nil) {
		return;
	}
	all = ((id (*)(id, SEL, BOOL, BOOL))objc_msgSend)((id)window_class,
	                                                  sel("allWindowsIncludingInternalWindows:onlyVisibleWindows:"), YES, NO);
	count = all != nil ? ((long (*)(id, SEL))objc_msgSend)(all, sel("count")) : 0;
	for (long i = 0; i < count; i++) {
		id w = ((id (*)(id, SEL, unsigned long))objc_msgSend)(all, sel("objectAtIndex:"), (unsigned long)i);
		const char *name = class_getName(object_getClass(w));
		CGRect f = ((CGRect (*)(id, SEL))objc_msgSend)(w, sel("frame"));
		double level = ((double (*)(id, SEL))objc_msgSend)(w, sel("windowLevel"));
		double alpha = ((double (*)(id, SEL))objc_msgSend)(w, sel("alpha"));
		BOOL hidden = ((BOOL (*)(id, SEL))objc_msgSend)(w, sel("isHidden"));

		snprintf(line, sizeof(line), "hakios: island: dump: window %s %.1f,%.1f %.1fx%.1f level %.0f alpha %.2f%s root %s\n",
		         name, f.origin.x, f.origin.y, f.size.width, f.size.height, level, alpha, hidden ? " hidden" : "",
		         class_getName(object_getClass(call(w, "rootViewController"))));
		say(line);
		if (strstr(name, "Aperture") != NULL) {
			sayf_lines("view", text_of(call(w, "recursiveDescription")), 12000);
		}
	}
	for (long i = 0; i < count; i++) {
		id w = ((id (*)(id, SEL, unsigned long))objc_msgSend)(all, sel("objectAtIndex:"), (unsigned long)i);
		id sa = call(call(w, "windowScene"), "systemApertureController");

		if (sa != nil) {
			sayf_lines("controller", text_of(call(sa, "description")), 3000);
			if (has(sa, "defaultIslandFrameInCoordinateSpace:")) {
				CGRect r = ((CGRect (*)(id, SEL, id))objc_msgSend)(sa, sel("defaultIslandFrameInCoordinateSpace:"), w);

				snprintf(line, sizeof(line), "hakios: island: dump: default island %.2f,%.2f %.2fx%.2f in %s\n",
				         r.origin.x, r.origin.y, r.size.width, r.size.height, class_getName(object_getClass(w)));
				say(line);
			}
			break;
		}
	}
}

__attribute__((constructor)) static void
island_start(void)
{
	char args[8192] = ""; /* f31b: i27 kern.bootargs is ~3.9 KB */
	size_t size = sizeof(args) - 1;
	struct vmg_prologue pro_answer, pro_copy;
	uintptr_t where_answer = 0, where_copy = 0;

	if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) != 0 || strstr(args, "vayu_island=1") == NULL) {
		return;                 /* (default 0: nothing of this is on) */
	}
	if (dlsym(RTLD_DEFAULT, "MGCopyAnswerWithError") == NULL) {
		say("hakios: island: no MGCopyAnswerWithError: MobileGestalt left alone\n");
		return;
	}
	/*
	 * (MGCopyAnswer first: our MGGetBoolAnswer goes past both, to MGCopyAnswerWithError. The second
	 * one failing takes the first back out, so that SpringBoard never has half a hook: the answers
	 * would then be ours in one function and MobileGestalt's in the other.)
	 */
	if (branch("MGCopyAnswer", (const void *)our_MGCopyAnswer, &pro_copy, &where_copy)) {
		if (branch("MGGetBoolAnswer", (const void *)our_MGGetBoolAnswer, &pro_answer, &where_answer)) {
			say("hakios: island: MobileGestalt says DeviceSupportsDynamicIsland\n");
		} else {
			unbranch("MGCopyAnswer", &pro_copy, where_copy);
		}
	}
	draw_black();
	place(args);
	if (strstr(args, "vayu_island_dump=1") != NULL) {
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 60 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{ dump(); });
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 180 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{ dump(); });
	}
}
