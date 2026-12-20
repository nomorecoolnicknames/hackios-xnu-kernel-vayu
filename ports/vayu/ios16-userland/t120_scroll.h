#ifndef HAKIOS_T120_SCROLL_H
#define HAKIOS_T120_SCROLL_H

#include <fcntl.h>
#include <mach/mach_time.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

typedef struct { float minimum, maximum, preferred; } t120s_range;

static void
t120s_log(const char *fmt, ...)
{
	static int cfd = -1;
	char buf[384];
	va_list ap;
	int n;
	if (cfd < 0) {
		cfd = open("/dev/console", O_WRONLY | O_NOCTTY);
	}
	va_start(ap, fmt);
	n = vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	if (n > 0) {
		if (n >= (int)sizeof(buf)) n = (int)sizeof(buf) - 1;
		if (cfd >= 0) (void)write(cfd, buf, (size_t)n);
		else (void)write(2, buf, (size_t)n);
	}
}

static int
t120s_boot_flag(const char *key)
{
	char buf[4096] = "";
	size_t sz = sizeof(buf) - 1;
	size_t klen = strlen(key);
	if (sysctlbyname("kern.bootargs", buf, &sz, NULL, 0) != 0) return 0;
	buf[sz < sizeof(buf) ? sz : sizeof(buf) - 1] = 0;
	const char *p = buf;
	while ((p = strstr(p, key)) != NULL) {
		if ((p == buf || p[-1] == ' ') && p[klen] == '=' && p[klen + 1] >= '1' && p[klen + 1] <= '9') {
			return p[klen + 1] - '0';
		}
		p += klen;
	}
	return 0;
}

static int
t120s_enabled(void)
{
	static int cached = -1;
	if (cached < 0) cached = t120s_boot_flag("t120_scroll");
	return cached;
}

static int
t120s_adaptive(void)
{
	static int cached = -1;
	if (cached < 0) cached = t120s_boot_flag("t120_scroll_adaptive");
	return cached;
}

static int
t120s_touch_diag(void)
{
	static int cached = -1;
	if (cached < 0) cached = t120s_boot_flag("t120_touch");
	return cached;
}

static uint64_t
t120s_now_us(void)
{
	static mach_timebase_info_data_t tb;
	if (tb.denom == 0) mach_timebase_info(&tb);
	return (mach_absolute_time() * tb.numer / tb.denom) / 1000ull;
}

static int
t120s_range_valid(t120s_range r)
{
	if (r.minimum == r.maximum && r.minimum == r.preferred) return 1;
	if (r.minimum == 0.0f && r.maximum == 0.0f && r.preferred == 0.0f) return 1;
	if (!(r.minimum > 0.0f)) return 0;
	if (r.preferred == 0.0f) return r.minimum <= r.maximum;
	return r.minimum <= r.preferred && r.preferred <= r.maximum;
}

static t120s_range
t120s_range_accepted(t120s_range r)
{
	if (t120s_range_valid(r)) return r;
	if (!(r.maximum > 0.0f) || r.maximum > 120.0f) r.maximum = 120.0f;
	if (!(r.preferred > 0.0f) || r.preferred > r.maximum) r.preferred = r.maximum;
	if (!(r.minimum > 0.0f) || r.minimum > r.preferred) r.minimum = r.preferred;
	return r;
}

static id (*t120s_orig_dl_target)(id, SEL, id, SEL);
static id (*t120s_orig_dl_display)(id, SEL, id, id, SEL);
static void (*t120s_orig_set_fps)(id, SEL, long);
static void (*t120s_orig_set_range)(id, SEL, t120s_range);
static double (*t120s_orig_min_dur)(id, SEL);
static double (*t120s_orig_dl_dur)(id, SEL);
static double (*t120s_orig_disp_rr)(id, SEL);
static int t120s_dldur_said, t120s_disprr_said;
static void (*t120s_orig_dyn_update)(id, SEL, t120s_range, t120s_range);
static void (*t120s_orig_grp_add)(id, SEL, t120s_range);
static void (*t120s_orig_sv_range)(id, SEL, t120s_range);

static int t120s_is_bd_proc;
static int t120s_birth_count;
static int t120s_min_said;
static int t120s_disp_said;

static int
t120s_link_paused(id link)
{
	if (link == nil) return 0;
	SEL s = sel_registerName("isPaused");
	if (!((BOOL (*)(id, SEL, SEL))objc_msgSend)(link, sel_registerName("respondsToSelector:"), s)) return 0;
	return ((BOOL (*)(id, SEL))objc_msgSend)(link, s) ? 1 : 0;
}

static int
t120s_target_wants_birth120(id target)
{
	if (t120s_is_bd_proc || t120s_enabled() >= 3) return 1;
	if (target == nil) return 0;
	const char *cn = class_getName(object_getClass(target));
	if (cn == NULL) return 0;
	return strstr(cn, "EventFetcher") != NULL ||
	    strstr(cn, "Digitizer") != NULL ||
	    strstr(cn, "DisplayLink") != NULL ||
	    strstr(cn, "ScrollView") != NULL ||
	    strstr(cn, "TableView") != NULL ||
	    strstr(cn, "CollectionView") != NULL ||
	    strstr(cn, "Gesture") != NULL ||
	    strstr(cn, "Animator") != NULL ||
	    strstr(cn, "Touch") != NULL ||
	    strstr(cn, "WKDisplayLink") != NULL;
}

static void
t120s_boost_link_at_birth(id link, id target, const char *via)
{
	if (link == nil || !t120s_enabled() || !t120s_target_wants_birth120(target)) return;
	t120s_range r = t120s_adaptive() ? (t120s_range){ 30.0f, 120.0f, 120.0f } :
	    (t120s_range){ 120.0f, 120.0f, 120.0f };
	if (t120s_orig_set_fps != NULL) {
		t120s_orig_set_fps(link, sel_registerName("setPreferredFramesPerSecond:"), 120);
	} else {
		((void (*)(id, SEL, long))objc_msgSend)(link, sel_registerName("setPreferredFramesPerSecond:"), 120);
	}
	if (t120s_orig_set_range != NULL) {
		t120s_orig_set_range(link, sel_registerName("setPreferredFrameRateRange:"), r);
	} else if (((BOOL (*)(id, SEL, SEL))objc_msgSend)(link, sel_registerName("respondsToSelector:"),
	    sel_registerName("setPreferredFrameRateRange:"))) {
		((void (*)(id, SEL, t120s_range))objc_msgSend)(link, sel_registerName("setPreferredFrameRateRange:"), r);
	}
	if (t120s_birth_count < 16) {
		t120s_birth_count++;
		const char *cn = target ? class_getName(object_getClass(target)) : "(nil)";
		t120s_log("hakios: %s: t120_scroll: birth120 via %s for %s\n",
		    getprogname(), via, cn ? cn : "?");
	}
}

static id
t120s_dl_target(id self, SEL cmd, id target, SEL sel)
{
	id link = t120s_orig_dl_target ? t120s_orig_dl_target(self, cmd, target, sel) : nil;
	t120s_boost_link_at_birth(link, target, "displayLinkWithTarget:");
	return link;
}

static id
t120s_dl_display(id self, SEL cmd, id disp, id target, SEL sel)
{
	id link = t120s_orig_dl_display ? t120s_orig_dl_display(self, cmd, disp, target, sel) : nil;
	t120s_boost_link_at_birth(link, target, "displayLinkWithDisplay:");
	return link;
}

static void
t120s_set_fps(id self, SEL cmd, long rate)
{
	long wanted = rate;
	if (t120s_enabled()) {
		if (t120s_adaptive()) {
			if (rate >= 60 && rate < 120) wanted = 120;
		} else if (rate >= 0 && rate < 120 && !(rate == 0 && t120s_link_paused(self))) {
			wanted = 120;
		}
	}
	if (t120s_orig_set_fps) t120s_orig_set_fps(self, cmd, wanted);
}

static void
t120s_set_range(id self, SEL cmd, t120s_range r)
{
	t120s_range wanted = r;
	if (t120s_enabled()) {
		int zero_paused = (r.minimum == 0.0f && r.maximum == 0.0f && r.preferred == 0.0f && t120s_link_paused(self));
		if (!zero_paused && r.preferred < 120.0f) {
			if (t120s_adaptive()) {
				if (!(wanted.minimum > 0.0f)) wanted.minimum = 30.0f;
				wanted.maximum = 120.0f;
				if (wanted.preferred > 0.0f) wanted.preferred = 120.0f;
			} else {
				wanted.minimum = 120.0f;
				wanted.maximum = 120.0f;
				wanted.preferred = 120.0f;
			}
		}
		wanted = t120s_range_accepted(wanted);
	}
	if (t120s_orig_set_range) t120s_orig_set_range(self, cmd, wanted);
}

static double
t120s_dl_dur(id self, SEL cmd)
{
	double orig = t120s_orig_dl_dur ? t120s_orig_dl_dur(self, cmd) : (1.0 / 60.0);
	double out = (t120s_enabled() && (orig == 0.0 || orig > 0.01)) ? (1.0 / 120.0) : orig;
	if (!t120s_dldur_said && t120s_enabled()) {
		t120s_dldur_said = 1;
		t120s_log("hakios: %s: t120_scroll: -[CADisplayLink duration] %.6f -> %.6f\n",
		    getprogname(), orig, out);
	}
	return out;
}

static double
t120s_disp_rr(id self, SEL cmd)
{
	double orig = t120s_orig_disp_rr ? t120s_orig_disp_rr(self, cmd) : (1.0 / 60.0);
	double out = orig;
	if (t120s_enabled()) {
		if (orig > 0.009 && orig < 0.1) out = 1.0 / 120.0;
		else if (orig >= 20.0 && orig < 120.0) out = 120.0;
	}
	if (!t120s_disprr_said && t120s_enabled()) {
		t120s_disprr_said = 1;
		t120s_log("hakios: %s: t120_scroll: -[CADisplay refreshRate] %.6f -> %.6f\n",
		    getprogname(), orig, out);
	}
	return out;
}

static double
t120s_min_dur(id self, SEL cmd)
{
	double orig = t120s_orig_min_dur ? t120s_orig_min_dur(self, cmd) : (1.0 / 60.0);
	if (!t120s_min_said) {
		t120s_min_said = 1;
		t120s_log("hakios: %s: t120_scroll: -[CADisplay minimumFrameDuration] %.6f -> 1/120\n",
		    getprogname(), orig);
	}
	return 1.0 / 120.0;
}

static void
t120s_dyn_update(id self, SEL cmd, t120s_range from, t120s_range to)
{
	if (t120s_enabled() && !(to.minimum == 0.0f && to.maximum == 0.0f && to.preferred == 0.0f) && to.preferred < 120.0f) {
		if (t120s_adaptive()) {
			if (!(to.minimum > 0.0f)) to.minimum = 30.0f;
			to.maximum = 120.0f;
			if (to.preferred > 0.0f) to.preferred = 120.0f;
		} else {
			to.minimum = 120.0f;
			to.maximum = 120.0f;
			to.preferred = 120.0f;
		}
	}
	to = t120s_range_accepted(to);
	if (t120s_orig_dyn_update) t120s_orig_dyn_update(self, cmd, from, to);
}

static void
t120s_grp_add(id self, SEL cmd, t120s_range r)
{
	if (t120s_enabled() && !(r.minimum == 0.0f && r.maximum == 0.0f && r.preferred == 0.0f) && r.preferred < 120.0f) {
		if (t120s_adaptive()) {
			if (!(r.minimum > 0.0f)) r.minimum = 30.0f;
			r.maximum = 120.0f;
			if (r.preferred > 0.0f) r.preferred = 120.0f;
		} else {
			r.minimum = 120.0f;
			r.maximum = 120.0f;
			r.preferred = 120.0f;
		}
	}
	r = t120s_range_accepted(r);
	if (t120s_orig_grp_add) t120s_orig_grp_add(self, cmd, r);
}

static void
t120s_sv_range(id self, SEL cmd, t120s_range r)
{
	if (t120s_enabled() && !(r.minimum == 0.0f && r.maximum == 0.0f && r.preferred == 0.0f)) {
		if (t120s_adaptive()) {
			if (!(r.minimum > 0.0f)) r.minimum = 30.0f;
			r.maximum = 120.0f;
			if (r.preferred > 0.0f) r.preferred = 120.0f;
		} else {
			r.minimum = 120.0f;
			r.maximum = 120.0f;
			r.preferred = 120.0f;
		}
	}
	r = t120s_range_accepted(r);
	if (t120s_orig_sv_range) t120s_orig_sv_range(self, cmd, r);
}

static float  t120s_f120(id s, SEL c) { (void)s; (void)c; return 120.0f; }
static double t120s_d120(id s, SEL c) { (void)s; (void)c; return 120.0; }
static long   t120s_i120(id s, SEL c) { (void)s; (void)c; return 120; }
static BOOL   t120s_no(id s, SEL c)   { (void)s; (void)c; return NO; }

static void
t120s_hook_ws_method(Class cls, const char *name)
{
	Method m = cls ? class_getInstanceMethod(cls, sel_registerName(name)) : NULL;
	const char *t = m ? method_getTypeEncoding(m) : NULL;
	IMP want = NULL;
	if (!m || !t) return;
	if (t[0] == 'f') want = (IMP)t120s_f120;
	else if (t[0] == 'd') want = (IMP)t120s_d120;
	else if (t[0] == 'B' || t[0] == 'c') want = (IMP)t120s_no;
	else if (t[0] == 'q' || t[0] == 'Q' || t[0] == 'l' || t[0] == 'L') want = (IMP)t120s_i120;
	if (want && method_getImplementation(m) != want) method_setImplementation(m, want);
}

static int
t120s_set_number(id obj, const char *selector, double value)
{
	SEL sel = sel_registerName(selector);
	Method m = obj != nil ? class_getInstanceMethod(object_getClass(obj), sel) : NULL;
	char type[8] = { 0 };
	if (m == NULL || method_getNumberOfArguments(m) < 3) return 0;
	method_getArgumentType(m, 2, type, sizeof(type));
	if (type[0] == 'f') { ((void (*)(id, SEL, float))objc_msgSend)(obj, sel, (float)value); return 1; }
	if (type[0] == 'd') { ((void (*)(id, SEL, double))objc_msgSend)(obj, sel, value); return 1; }
	if (type[0] == 'B' || type[0] == 'c') { ((void (*)(id, SEL, bool))objc_msgSend)(obj, sel, value != 0.0); return 1; }
	return 0;
}

static void
t120s_display_setters(void)
{
	if (!t120s_enabled() || t120s_disp_said) return;
	Class ws_cls = objc_getClass("CAWindowServer");
	id ws = ws_cls ? ((id (*)(id, SEL))objc_msgSend)((id)ws_cls, sel_registerName("serverIfRunning")) : nil;
	id displays = ws ? ((id (*)(id, SEL))objc_msgSend)(ws, sel_registerName("displays")) : nil;
	unsigned long n = displays ? ((unsigned long (*)(id, SEL))objc_msgSend)(displays, sel_registerName("count")) : 0;
	for (unsigned long i = 0; i < n; i++) {
		id d = ((id (*)(id, SEL, unsigned long))objc_msgSend)(displays, sel_registerName("objectAtIndex:"), i);
		if (d == nil) continue;
		int a = t120s_set_number(d, "setMaximumRefreshRate:", 120.0);
		int b = t120s_set_number(d, "setIdealRefreshRate:", 120.0);
		int c = t120s_set_number(d, "setUsesPreferredModeRefreshRate:", 0.0);
		if (!t120s_disp_said) {
			t120s_disp_said = 1;
			t120s_log("hakios: %s: t120_scroll: CAWindowServerDisplay setters max=%d ideal=%d prefModeOff=%d\n",
			    getprogname(), a, b, c);
		}
	}
}

/* ---- Optional probe-only T30 touch-rate telemetry (t120_touch=1, default 0) ---- */
static void (*t120s_orig_bd_fired)(id, SEL);
static void (*t120s_orig_bd_fired1)(id, SEL, id);
static void (*t120s_orig_bd_sched)(id, SEL, void *, id, id);
static void (*t120s_orig_ui_fired)(id, SEL, id);
static void (*t120s_orig_ui_hid)(id, SEL, void *);
static void (*t120s_orig_send_ev)(id, SEL, id);
static uint64_t t120s_diag_t0;
static unsigned t120s_diag_bd_link, t120s_diag_bd_post;
static unsigned t120s_diag_ui_link, t120s_diag_ui_hid, t120s_diag_send_touch;
static double t120s_diag_last_dur, t120s_diag_real_dt;
static long t120s_diag_last_pref;

static void
t120s_diag_maybe_print(void)
{
	uint64_t now = t120s_now_us();
	if (t120s_diag_t0 == 0) { t120s_diag_t0 = now; return; }
	if (now - t120s_diag_t0 >= 1000000ull) {
		uint64_t ms = (now - t120s_diag_t0) / 1000ull;
		if (t120s_is_bd_proc) {
			if (t120s_diag_bd_link || t120s_diag_bd_post) {
				t120s_log("hakios: backboardd: T30: %llu ms: bd_link %u, posted %u\n",
				    (unsigned long long)ms, t120s_diag_bd_link, t120s_diag_bd_post);
			}
			t120s_diag_bd_link = t120s_diag_bd_post = 0;
		} else {
			if (t120s_diag_send_touch || t120s_diag_ui_link || t120s_diag_ui_hid) {
				t120s_log("hakios: %s: T30: %llu ms: sendEvent %u, hid_rx %u, fetcher_link %u (dur %.5f real_dt %.2fms pref %ld)\n",
				    getprogname(), (unsigned long long)ms, t120s_diag_send_touch, t120s_diag_ui_hid,
				    t120s_diag_ui_link, t120s_diag_last_dur, t120s_diag_real_dt * 1000.0, t120s_diag_last_pref);
			}
			t120s_diag_send_touch = t120s_diag_ui_link = t120s_diag_ui_hid = 0;
		}
		t120s_diag_t0 = now;
	}
}

static void
t120s_bd_fired(id self, SEL cmd)
{
	t120s_diag_bd_link++;
	t120s_diag_maybe_print();
	if (t120s_orig_bd_fired) t120s_orig_bd_fired(self, cmd);
}

static void
t120s_bd_sched(id self, SEL cmd, void *ev, id dig, id cli)
{
	t120s_diag_bd_post++;
	t120s_diag_maybe_print();
	if (t120s_orig_bd_sched) t120s_orig_bd_sched(self, cmd, ev, dig, cli);
}

static void
t120s_bd_fired1(id self, SEL cmd, id link)
{
	t120s_diag_bd_link++;
	t120s_diag_maybe_print();
	if (t120s_orig_bd_fired1) t120s_orig_bd_fired1(self, cmd, link);
}

static void
t120s_ui_hid(id self, SEL cmd, void *ev)
{
	t120s_diag_ui_hid++;
	t120s_diag_maybe_print();
	if (t120s_orig_ui_hid) t120s_orig_ui_hid(self, cmd, ev);
}

static void
t120s_ui_fired(id self, SEL cmd, id link)
{
	t120s_diag_ui_link++;
	if (link != nil) {
		double ts = ((double (*)(id, SEL))objc_msgSend)(link, sel_registerName("timestamp"));
		double tts = ((double (*)(id, SEL))objc_msgSend)(link, sel_registerName("targetTimestamp"));
		t120s_diag_real_dt = tts - ts;
		t120s_diag_last_dur = ((double (*)(id, SEL))objc_msgSend)(link, sel_registerName("duration"));
		t120s_diag_last_pref = ((long (*)(id, SEL))objc_msgSend)(link, sel_registerName("preferredFramesPerSecond"));
	}
	t120s_diag_maybe_print();
	if (t120s_orig_ui_fired) t120s_orig_ui_fired(self, cmd, link);
}

static void
t120s_send_ev(id self, SEL cmd, id ev)
{
	if (ev != nil) {
		long t = ((long (*)(id, SEL))objc_msgSend)(ev, sel_registerName("type"));
		if (t == 0) { /* UIEventTypeTouches */
			t120s_diag_send_touch++;
			t120s_diag_maybe_print();
		}
	}
	if (t120s_orig_send_ev) t120s_orig_send_ev(self, cmd, ev);
}

static void
t120s_install(int is_backboardd)
{
	if (!t120s_enabled()) return;
	t120s_is_bd_proc = is_backboardd;
	Class dl = objc_getClass("CADisplayLink");
	if (dl != NULL) {
		Method m;
		m = class_getInstanceMethod(dl, sel_registerName("setPreferredFramesPerSecond:"));
		if (m && t120s_orig_set_fps == NULL && method_getImplementation(m) != (IMP)t120s_set_fps)
			t120s_orig_set_fps = (void (*)(id, SEL, long))method_setImplementation(m, (IMP)t120s_set_fps);
		m = class_getInstanceMethod(dl, sel_registerName("setPreferredFrameRateRange:"));
		if (m && t120s_orig_set_range == NULL && method_getImplementation(m) != (IMP)t120s_set_range)
			t120s_orig_set_range = (void (*)(id, SEL, t120s_range))method_setImplementation(m, (IMP)t120s_set_range);
		m = class_getClassMethod(dl, sel_registerName("displayLinkWithTarget:selector:"));
		if (m && t120s_orig_dl_target == NULL && method_getImplementation(m) != (IMP)t120s_dl_target)
			t120s_orig_dl_target = (id (*)(id, SEL, id, SEL))method_setImplementation(m, (IMP)t120s_dl_target);
		m = class_getClassMethod(dl, sel_registerName("displayLinkWithDisplay:target:selector:"));
		if (m && t120s_orig_dl_display == NULL && method_getImplementation(m) != (IMP)t120s_dl_display)
			t120s_orig_dl_display = (id (*)(id, SEL, id, id, SEL))method_setImplementation(m, (IMP)t120s_dl_display);
		m = class_getInstanceMethod(dl, sel_registerName("duration"));
		if (m && t120s_orig_dl_dur == NULL && method_getTypeEncoding(m) && method_getTypeEncoding(m)[0] == 'd' && method_getImplementation(m) != (IMP)t120s_dl_dur)
			t120s_orig_dl_dur = (double (*)(id, SEL))method_setImplementation(m, (IMP)t120s_dl_dur);
	}
	Class disp = objc_getClass("CADisplay");
	if (disp != NULL) {
		Method m = class_getInstanceMethod(disp, sel_registerName("minimumFrameDuration"));
		const char *t = m ? method_getTypeEncoding(m) : NULL;
		if (m && t120s_orig_min_dur == NULL && t && t[0] == 'd' && method_getImplementation(m) != (IMP)t120s_min_dur)
			t120s_orig_min_dur = (double (*)(id, SEL))method_setImplementation(m, (IMP)t120s_min_dur);
		m = class_getInstanceMethod(disp, sel_registerName("refreshRate"));
		t = m ? method_getTypeEncoding(m) : NULL;
		if (m && t120s_orig_disp_rr == NULL && t && t[0] == 'd' && method_getImplementation(m) != (IMP)t120s_disp_rr)
			t120s_orig_disp_rr = (double (*)(id, SEL))method_setImplementation(m, (IMP)t120s_disp_rr);
	}
	if (is_backboardd) {
		Class ws = objc_getClass("CAWindowServerDisplay");
		if (ws != NULL) {
			t120s_hook_ws_method(ws, "refreshRate");
			t120s_hook_ws_method(ws, "maximumRefreshRate");
			t120s_hook_ws_method(ws, "idealRefreshRate");
			t120s_hook_ws_method(ws, "hardwareRefreshRate");
			t120s_hook_ws_method(ws, "usesPreferredModeRefreshRate");
		}
		t120s_display_setters();
		if (t120s_touch_diag()) {
			static int bd_logged = 0;
			Class bdl = objc_getClass("BKDisplayLink");
			int h0 = 0, h1 = 0, hs = 0;
			if (bdl) {
				Method m = class_getInstanceMethod(bdl, sel_registerName("_thread_displayLinkFired:"));
				if (m) {
					h1 = 1;
					if (t120s_orig_bd_fired1 == NULL && method_getImplementation(m) != (IMP)t120s_bd_fired1)
						t120s_orig_bd_fired1 = (void (*)(id, SEL, id))method_setImplementation(m, (IMP)t120s_bd_fired1);
				} else {
					m = class_getInstanceMethod(bdl, sel_registerName("_thread_displayLinkFired"));
					if (m) {
						h0 = 1;
						if (t120s_orig_bd_fired == NULL && method_getImplementation(m) != (IMP)t120s_bd_fired)
							t120s_orig_bd_fired = (void (*)(id, SEL))method_setImplementation(m, (IMP)t120s_bd_fired);
					}
				}
			}
			Class sch = objc_getClass("BKDigitizerEventSchedulerWithDisplayLink");
			if (sch) {
				Method m = class_getInstanceMethod(sch, sel_registerName("scheduleEvent:fromDigitizer:toClient:"));
				if (m) {
					hs = 1;
					if (t120s_orig_bd_sched == NULL && method_getImplementation(m) != (IMP)t120s_bd_sched)
						t120s_orig_bd_sched = (void (*)(id, SEL, void *, id, id))method_setImplementation(m, (IMP)t120s_bd_sched);
				}
			}
			if (!bd_logged) {
				bd_logged = 1;
				t120s_log("hakios: backboardd: T30 hooks: bdl=%p fired1=%d fired0=%d sch=%p sched=%d\n",
				    (void *)bdl, h1, h0, (void *)sch, hs);
			}
		}
	} else {
		Class dyn = objc_getClass("CADynamicFrameRateSource");
		if (dyn != NULL) {
			Method m = class_getInstanceMethod(dyn, sel_registerName("updateFrameRateRange:toRange:"));
			if (m && t120s_orig_dyn_update == NULL && method_getImplementation(m) != (IMP)t120s_dyn_update)
				t120s_orig_dyn_update = (void (*)(id, SEL, t120s_range, t120s_range))method_setImplementation(m, (IMP)t120s_dyn_update);
		}
		Class grp = objc_getClass("CAFrameRateRangeGroup");
		if (grp != NULL) {
			Method m = class_getInstanceMethod(grp, sel_registerName("addFrameRateRange:"));
			if (m && t120s_orig_grp_add == NULL && method_getImplementation(m) != (IMP)t120s_grp_add)
				t120s_orig_grp_add = (void (*)(id, SEL, t120s_range))method_setImplementation(m, (IMP)t120s_grp_add);
		}
		Class sv = objc_getClass("UIScrollView");
		if (sv != NULL) {
			Method m = class_getInstanceMethod(sv, sel_registerName("_setPreferredFrameRateRange:"));
			if (m && t120s_orig_sv_range == NULL && method_getImplementation(m) != (IMP)t120s_sv_range)
				t120s_orig_sv_range = (void (*)(id, SEL, t120s_range))method_setImplementation(m, (IMP)t120s_sv_range);
		}
		if (t120s_touch_diag()) {
			Class ef = objc_getClass("UIEventFetcher");
			if (ef) {
				Method m = class_getInstanceMethod(ef, sel_registerName("displayLinkDidFire:"));
				if (m && t120s_orig_ui_fired == NULL && method_getImplementation(m) != (IMP)t120s_ui_fired)
					t120s_orig_ui_fired = (void (*)(id, SEL, id))method_setImplementation(m, (IMP)t120s_ui_fired);
				Method mh = class_getInstanceMethod(ef, sel_registerName("_receiveHIDEvent:"));
				if (mh && t120s_orig_ui_hid == NULL && method_getImplementation(mh) != (IMP)t120s_ui_hid)
					t120s_orig_ui_hid = (void (*)(id, SEL, void *))method_setImplementation(mh, (IMP)t120s_ui_hid);
			}
			Class app = objc_getClass("UIApplication");
			if (app) {
				Method m = class_getInstanceMethod(app, sel_registerName("sendEvent:"));
				if (m && t120s_orig_send_ev == NULL && method_getImplementation(m) != (IMP)t120s_send_ev)
					t120s_orig_send_ev = (void (*)(id, SEL, id))method_setImplementation(m, (IMP)t120s_send_ev);
			}
		}
	}
}
#endif
